#include "fgw/scheduler.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <queue>
#include <stdexcept>
#include <utility>

namespace fgw {

const char* instanceStateName(InstanceState state) {
    switch (state) {
        case InstanceState::Cold:
            return "Cold";
        case InstanceState::Starting:
            return "Starting";
        case InstanceState::Ready:
            return "Ready";
        case InstanceState::Draining:
            return "Draining";
        case InstanceState::Terminated:
            return "Terminated";
    }
    return "Unknown";
}

const char* requestStatusName(RequestStatus status) {
    switch (status) {
        case RequestStatus::Queued:
            return "Queued";
        case RequestStatus::Dispatched:
            return "Dispatched";
        case RequestStatus::Completed:
            return "Completed";
        case RequestStatus::TimedOut:
            return "TimedOut";
        case RequestStatus::Rejected:
            return "Rejected";
    }
    return "Unknown";
}

namespace {

enum EventType {
    kColdReady = 1,
    kRequestDone = 2,
    kQueueTimeout = 3,
    kGraceExpire = 4,
};

struct Event {
    Time at = 0;
    uint64_t seq = 0;
    int type = 0;
    uint64_t a = 0;
    uint64_t b = 0;
    // Generation token used to invalidate superseded grace timers.
    uint64_t generation = 0;
};

// Min-heap ordering: earliest time first, then deterministic insertion order.
struct EventOrder {
    bool operator()(const Event& lhs, const Event& rhs) const {
        if (lhs.at != rhs.at) {
            return lhs.at > rhs.at;
        }
        return lhs.seq > rhs.seq;
    }
};

int ceilDiv(int numerator, int denominator) {
    return (numerator + denominator - 1) / denominator;
}

// Short-window arrival rate with exponential smoothing.
//
// The raw signal is the number of arrivals inside the short window divided by
// the window length; an EWMA smooths that signal across observations. The
// smoothed estimate also decays exponentially with virtual elapsed time using
// the window as its time constant, and aged arrivals are pruned, so the
// predictor naturally returns to zero during long traffic gaps instead of
// pinning the warm target at its burst-time peak.
// Rate unit: requests per nanosecond.
class ArrivalEstimator {
public:
    ArrivalEstimator(Time window, double alpha)
        : window_(window), alpha_(alpha) {}

    void observe(Time at) {
        decayTo(at);
        arrivals_.push_back(at);
        prune(at);
        const double instant_rate =
            static_cast<double>(arrivals_.size()) / static_cast<double>(window_);
        if (!initialized_) {
            ewma_rate_ = instant_rate;
            initialized_ = true;
        } else {
            ewma_rate_ = alpha_ * instant_rate + (1.0 - alpha_) * ewma_rate_;
        }
        last_touch_ = at;
    }

    // Current smoothed rate after time decay and window pruning.
    double rateAt(Time now) {
        decayTo(now);
        prune(now);
        return ewma_rate_;
    }

    bool hasRecentArrival(Time now) {
        prune(now);
        return !arrivals_.empty();
    }

    double ratePerNs() const { return ewma_rate_; }

private:
    void prune(Time now) {
        const Time cutoff = now - window_;
        while (!arrivals_.empty() && arrivals_.front() < cutoff) {
            arrivals_.pop_front();
        }
    }

    void decayTo(Time now) {
        if (!initialized_) {
            last_touch_ = now;
            return;
        }
        const Time elapsed = now - last_touch_;
        if (elapsed > 0) {
            const double factor =
                std::exp(-static_cast<double>(elapsed) /
                         static_cast<double>(window_));
            ewma_rate_ *= factor;
        }
        last_touch_ = now;
    }

    Time window_;
    double alpha_;
    std::deque<Time> arrivals_;
    double ewma_rate_ = 0.0;
    bool initialized_ = false;
    Time last_touch_ = -1;
};

} // namespace

struct FunctionScheduler::Impl {
    Config config;
    Listener* listener = nullptr;
    Time now = 0;

    uint64_t next_instance_id = 1;
    uint64_t next_request_id = 1;
    uint64_t next_event_seq = 1;

    uint64_t grace_generation = 0;
    bool grace_waiting = false;
    Time grace_expires_at = 0;
    // Set when the scale-to-zero grace has expired and the pool was drained;
    // proactive warm prediction must not resurrect instances until a new
    // arrival explicitly reactivates the function.
    bool scale_to_zero_committed = false;

    std::vector<Instance> instances;
    std::unordered_map<uint64_t, Request> requests;
    std::deque<uint64_t> queue;
    std::priority_queue<Event, std::vector<Event>, EventOrder> events;
    ArrivalEstimator estimator;
    Stats stats;

    explicit Impl(Config cfg)
        : config(std::move(cfg)),
          estimator(config.rate_window, config.ewma_alpha) {
        config.validate();
        // Bootstrap configured baseline warm replicas (min_warm_instances == 0
        // keeps the system eligible for full scale-to-zero).
        for (int i = 0; i < config.min_warm_instances; ++i) {
            launchCold();
        }
    }

    Instance* findInstance(uint64_t id) {
        for (Instance& instance : instances) {
            if (instance.id == id) {
                return &instance;
            }
        }
        return nullptr;
    }

    Request* findRequest(uint64_t id) {
        auto found = requests.find(id);
        return found == requests.end() ? nullptr : &found->second;
    }

    void schedule(Time at, int type, uint64_t a = 0, uint64_t b = 0,
                  uint64_t generation = 0) {
        events.push(Event{at, next_event_seq++, type, a, b, generation});
    }

    void transition(Instance& instance, InstanceState target) {
        const InstanceState from = instance.state;
        if (from == target) {
            return;
        }
        instance.state = target;
        instance.state_since = now;
        if (listener != nullptr) {
            listener->onInstanceTransition(now, instance.id, from, target);
        }
    }

    // Create a Cold slot and launch it immediately: Cold -> Starting, and
    // schedule the Starting -> Ready transition at now + T_cold.
    uint64_t launchCold() {
        Instance instance;
        instance.id = next_instance_id++;
        instance.state = InstanceState::Cold;
        instance.created_at = now;
        instance.state_since = now;
        instances.push_back(instance);
        const uint64_t id = instance.id;
        ++stats.cold_starts;

        Instance* live = findInstance(id);
        transition(*live, InstanceState::Starting);
        live->ready_at = now + config.cold_start_duration;
        schedule(live->ready_at, kColdReady, id);
        return id;
    }

    // Tiered selection: first Ready instances below the soft limit, choosing
    // the lightest load; otherwise Ready instances below the hard limit.
    // Ties break by id for deterministic behaviour.
    uint64_t selectReadyForLimit(int concurrency_limit) const {
        uint64_t best_id = 0;
        int best_load = std::numeric_limits<int>::max();
        for (const Instance& instance : instances) {
            if (instance.state != InstanceState::Ready) {
                continue;
            }
            if (instance.in_flight >= concurrency_limit) {
                continue;
            }
            if (instance.in_flight < best_load ||
                (instance.in_flight == best_load && instance.id < best_id)) {
                best_load = instance.in_flight;
                best_id = instance.id;
            }
        }
        return best_id;
    }

    uint64_t selectReadyInstance() const {
        if (uint64_t id = selectReadyForLimit(config.soft_concurrency); id != 0) {
            return id;
        }
        return selectReadyForLimit(config.hard_concurrency);
    }

    // Assign a request to a Ready instance. The hard red line is enforced by
    // construction of the selector plus this defensive check.
    void assign(Request& request, uint64_t instance_id, bool from_queue) {
        Instance* instance = findInstance(instance_id);
        if (instance == nullptr || instance->state != InstanceState::Ready ||
            instance->in_flight >= config.hard_concurrency) {
            throw std::runtime_error(
                "scheduler invariant violated: no hard-capacity Ready instance");
        }
        request.status = RequestStatus::Dispatched;
        request.instance_id = instance_id;
        request.dispatched_at = now;
        ++instance->in_flight;

        if (listener != nullptr) {
            listener->onRequestDispatched(now, request.id, instance_id);
        }
        if (request.service_time > 0) {
            schedule(now + request.service_time, kRequestDone, request.id);
        }
        if (from_queue) {
            ++stats.dispatched_from_queue;
        }
    }

    // Drain the FIFO queue whenever Ready capacity exists (cold readiness or
    // request completion frees concurrency slots).
    void pumpQueue() {
        while (!queue.empty()) {
            const uint64_t request_id = queue.front();
            Request* request = findRequest(request_id);
            if (request == nullptr || request->status != RequestStatus::Queued) {
                queue.pop_front();
                continue;
            }
            const uint64_t instance_id = selectReadyInstance();
            if (instance_id == 0) {
                break;
            }
            queue.pop_front();
            assign(*request, instance_id, true);
        }
    }

    void cancelGrace(const char* reason) {
        if (!grace_waiting) {
            return;
        }
        grace_waiting = false;
        ++grace_generation; // stale grace event becomes a no-op
        ++stats.grace_cancels;
        if (listener != nullptr) {
            listener->onGraceCancelled(now, reason);
        }
    }

    void armGrace() {
        grace_waiting = true;
        ++grace_generation;
        grace_expires_at = now + config.idle_grace_period;
        schedule(grace_expires_at, kGraceExpire, 0, 0, grace_generation);
        ++stats.grace_arms;
        if (listener != nullptr) {
            listener->onGraceArmed(now, grace_expires_at);
        }
    }

    bool hasScaleDownCandidate() const {
        for (const Instance& instance : instances) {
            if (instance.state == InstanceState::Cold ||
                instance.state == InstanceState::Starting ||
                instance.state == InstanceState::Ready) {
                return true;
            }
        }
        return false;
    }

    int totalInFlight() const {
        int total = 0;
        for (const Instance& instance : instances) {
            total += instance.in_flight;
        }
        return total;
    }

    // Draining instances only reach Terminated once every in-flight request
    // has finished.
    void reapDrained() {
        for (Instance& instance : instances) {
            if (instance.state == InstanceState::Draining &&
                instance.in_flight == 0) {
                transition(instance, InstanceState::Terminated);
            }
        }
    }

    void updateGrace() {
        const bool idle = queue.empty() && totalInFlight() == 0;
        if (idle) {
            if (!grace_waiting && hasScaleDownCandidate()) {
                armGrace();
            }
        } else if (grace_waiting) {
            // Defensive path: normal arrivals cancel the timer at submit time.
            cancelGrace("work-resumed");
        }
    }

    // Proactive warm target from the EWMA arrival rate and T_cold:
    // expected arrivals during one cold start / soft slots per instance,
    // plus configured redundancy, clamped to max_instances. The predictor
    // only acts on fresh short-window evidence and never overrides a
    // committed scale-to-zero decision.
    int computeWarmTarget() {
        int target = config.min_warm_instances;
        if (config.enable_warm_prediction && !scale_to_zero_committed) {
            const double rate = estimator.rateAt(now);
            if (estimator.hasRecentArrival(now) && rate > 0.0 &&
                config.cold_start_duration > 0) {
                const double expected_arrivals =
                    rate * static_cast<double>(config.cold_start_duration);
                const int predicted = static_cast<int>(std::ceil(
                    expected_arrivals /
                    static_cast<double>(config.soft_concurrency)));
                target = std::max(target, predicted + config.warm_redundancy);
            }
        }
        return std::min(target, config.max_instances);
    }

    // Coalesced scaling decision.
    //
    // The reactive batch is ceil(queued / soft_concurrency): the whole current
    // backlog is merged into one target replica count instead of one cold
    // slot per request. The delta against already-live Cold/Starting/Ready
    // instances (including slots born by earlier reconciliations) is created,
    // and the result is truncated by max_instances.
    void reconcileScaling() {
        const int queued = static_cast<int>(queue.size());
        const int reactive_target =
            queued > 0 ? ceilDiv(queued, config.soft_concurrency) : 0;
        const int warm_target = computeWarmTarget();
        int target = std::max(reactive_target, warm_target);
        target = std::min(target, config.max_instances);

        int serving_live = 0;
        int total_live = 0;
        for (const Instance& instance : instances) {
            if (instance.state == InstanceState::Terminated) {
                continue;
            }
            ++total_live;
            if (instance.state == InstanceState::Cold ||
                instance.state == InstanceState::Starting ||
                instance.state == InstanceState::Ready) {
                ++serving_live;
            }
        }

        const int headroom = config.max_instances - total_live;
        int created = 0;
        const int wanted = target - serving_live;
        if (wanted > 0 && headroom > 0) {
            created = std::min(wanted, headroom);
            for (int i = 0; i < created; ++i) {
                launchCold();
            }
        }
        if (listener != nullptr) {
            listener->onScalingDecision(now, target, created, serving_live);
        }
    }

    void reconcile() {
        reapDrained();
        pumpQueue();
        reconcileScaling();
        updateGrace();
    }

    void handleColdReady(uint64_t id) {
        Instance* instance = findInstance(id);
        if (instance == nullptr || instance->state != InstanceState::Starting) {
            return; // stale/duplicate event
        }
        transition(*instance, InstanceState::Ready);
    }

    void completeDispatched(uint64_t request_id) {
        Request* request = findRequest(request_id);
        if (request == nullptr) {
            throw std::invalid_argument("completeRequest: unknown request id");
        }
        if (request->status != RequestStatus::Dispatched) {
            throw std::logic_error(
                "completeRequest: request is not in Dispatched state");
        }
        Instance* instance = findInstance(request->instance_id);
        request->status = RequestStatus::Completed;
        request->finished_at = now;
        if (instance != nullptr) {
            --instance->in_flight;
        }
        ++stats.completed;
        if (listener != nullptr) {
            listener->onRequestCompleted(now, request->id, request->instance_id);
        }
    }

    void handleRequestDoneEvent(uint64_t id) {
        Request* request = findRequest(id);
        if (request == nullptr || request->status != RequestStatus::Dispatched) {
            return; // external completion already happened or request vanished
        }
        completeDispatched(id);
    }

    void handleQueueTimeout(uint64_t id) {
        Request* request = findRequest(id);
        if (request == nullptr || request->status != RequestStatus::Queued) {
            return; // dispatched before its deadline: stale timeout
        }
        auto position = std::find(queue.begin(), queue.end(), id);
        if (position != queue.end()) {
            queue.erase(position);
        }
        request->status = RequestStatus::TimedOut;
        request->finished_at = now;
        ++stats.timed_out;
        if (listener != nullptr) {
            listener->onRequestTimedOut(now, id);
        }
        // The following reconcile() recomputes ceil(queued / soft) from the
        // shrunken queue, so released slots immediately lower the required
        // cold-start count.
    }

    void handleGraceExpire(const Event& event) {
        if (!grace_waiting || event.generation != grace_generation) {
            return; // timer was cancelled/superseded
        }
        grace_waiting = false;
        ++stats.grace_expiries;
        if (listener != nullptr) {
            listener->onGraceExpired(now);
        }
        // Scale-to-zero drain: every serving Ready instance stops accepting
        // new traffic; reapDrained() finishes the chain once in-flight is 0.
        for (Instance& instance : instances) {
            if (instance.state == InstanceState::Ready) {
                transition(instance, InstanceState::Draining);
            }
        }
        reapDrained();
        scale_to_zero_committed = true;
    }

    void processEvent(const Event& event) {
        switch (event.type) {
            case kColdReady:
                handleColdReady(event.a);
                break;
            case kRequestDone:
                handleRequestDoneEvent(event.a);
                break;
            case kQueueTimeout:
                handleQueueTimeout(event.a);
                break;
            case kGraceExpire:
                handleGraceExpire(event);
                break;
            default:
                break;
        }
        reconcile();
    }

    void advanceTo(Time target) {
        if (target < now) {
            throw std::invalid_argument(
                "FunctionScheduler: virtual clock moved backwards");
        }
        while (!events.empty() && events.top().at <= target) {
            Event event = events.top();
            events.pop();
            now = event.at;
            processEvent(event);
        }
        now = target;
    }
};

FunctionScheduler::FunctionScheduler(Config config, Listener* listener)
    : impl_(std::make_unique<Impl>(std::move(config))) {
    impl_->listener = listener;
}

FunctionScheduler::~FunctionScheduler() = default;

void FunctionScheduler::setListener(Listener* listener) {
    impl_->listener = listener;
}

Time FunctionScheduler::now() const { return impl_->now; }

const Config& FunctionScheduler::config() const { return impl_->config; }

const Stats& FunctionScheduler::stats() const { return impl_->stats; }

const std::vector<Instance>& FunctionScheduler::instances() const {
    return impl_->instances;
}

const std::unordered_map<uint64_t, Request>& FunctionScheduler::requests()
    const {
    return impl_->requests;
}

std::vector<uint64_t> FunctionScheduler::queuedIds() const {
    return std::vector<uint64_t>(impl_->queue.begin(), impl_->queue.end());
}

std::size_t FunctionScheduler::queuedCount() const {
    return impl_->queue.size();
}

int FunctionScheduler::totalInFlight() const {
    return impl_->totalInFlight();
}

int FunctionScheduler::readyCount() const {
    int count = 0;
    for (const Instance& instance : impl_->instances) {
        if (instance.state == InstanceState::Ready) {
            ++count;
        }
    }
    return count;
}

int FunctionScheduler::liveCount() const {
    int count = 0;
    for (const Instance& instance : impl_->instances) {
        if (instance.state != InstanceState::Terminated) {
            ++count;
        }
    }
    return count;
}

bool FunctionScheduler::graceActive() const { return impl_->grace_waiting; }

double FunctionScheduler::estimatedRatePerNs() const {
    return impl_->estimator.ratePerNs();
}

SubmitResult FunctionScheduler::submit(const SubmitOptions& options) {
    Impl& d = *impl_;

    SubmitResult result;
    // A new arrival reactivates a function that had committed scale-to-zero.
    d.scale_to_zero_committed = false;
    const uint64_t id =
        options.id != 0 ? options.id : d.next_request_id++;
    if (d.requests.find(id) != d.requests.end()) {
        throw std::invalid_argument("FunctionScheduler: duplicate request id");
    }
    if (options.id != 0) {
        d.next_request_id = std::max(d.next_request_id, id + 1);
    }
    result.request_id = id;
    ++d.stats.submitted;

    d.estimator.observe(d.now);

    // Any arrival during the idle grace window immediately aborts scale-down.
    d.cancelGrace("new-request-arrived");

    Request request;
    request.id = id;
    request.arrived_at = d.now;
    request.service_time = options.service_time > 0 ? options.service_time : 0;
    const Time timeout = options.queue_timeout >= 0
                             ? options.queue_timeout
                             : d.config.queue_wait_timeout;
    request.deadline = d.now + timeout;
    request.status = RequestStatus::Queued;
    d.requests.emplace(id, request);
    Request& stored = d.requests.find(id)->second;

    const uint64_t instance_id = d.selectReadyInstance();
    if (instance_id != 0) {
        d.assign(stored, instance_id, false);
        result.accepted = true;
        result.routed = true;
        result.instance_id = instance_id;
        ++d.stats.routed_immediately;
    } else if (static_cast<int>(d.queue.size()) < d.config.queue_capacity) {
        d.queue.push_back(id);
        d.schedule(stored.deadline, kQueueTimeout, id);
        ++d.stats.queued;
        if (d.listener != nullptr) {
            d.listener->onRequestQueued(d.now, id);
        }
        result.accepted = true;
        result.queued = true;
    } else {
        stored.status = RequestStatus::Rejected;
        ++d.stats.rejected;
        result.reject_reason = "queue-capacity-exceeded";
        if (d.listener != nullptr) {
            d.listener->onRequestRejected(d.now, id,
                                           "queue-capacity-exceeded");
        }
    }

    d.reconcile();
    return result;
}

void FunctionScheduler::completeRequest(uint64_t request_id) {
    Impl& d = *impl_;
    d.completeDispatched(request_id);
    d.reconcile();
}

int FunctionScheduler::beginDrain() {
    Impl& d = *impl_;
    int drained = 0;
    for (Instance& instance : d.instances) {
        if (instance.state == InstanceState::Ready) {
            d.transition(instance, InstanceState::Draining);
            ++drained;
        }
    }
    d.reapDrained();
    d.reconcile();
    return drained;
}

void FunctionScheduler::advanceTo(Time target_time) {
    impl_->advanceTo(target_time);
}

void FunctionScheduler::advanceBy(Time delta) {
    if (delta < 0) {
        throw std::invalid_argument("FunctionScheduler: negative advance");
    }
    impl_->advanceTo(impl_->now + delta);
}

} // namespace fgw
