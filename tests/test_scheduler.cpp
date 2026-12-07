// Deterministic discrete-event simulation tests for the fgw core.
//
// Every scenario drives the explicit virtual clock and asserts the exact
// coalescing arithmetic, the hard concurrency red line, queue timeout slot
// reclamation, and grace cancellation / graceful drain semantics.

#include "fgw/gateway.hpp"
#include "fgw/scheduler.hpp"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace fgw;

namespace {

int g_checks = 0;
int g_failures = 0;

std::ostream& operator<<(std::ostream& os, InstanceState state) {
    return os << instanceStateName(state);
}

std::ostream& operator<<(std::ostream& os, RequestStatus status) {
    return os << requestStatusName(status);
}

template <typename T>
std::ostream& operator<<(std::ostream& os, const std::vector<T>& values) {
    os << '[';
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            os << ',';
        }
        os << values[i];
    }
    return os << ']';
}

template <typename T>
std::string formatValue(const T& value) {
    std::ostringstream out;
    out << value;
    return out.str();
}

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        ++g_checks;                                                                            \
        if (!(cond)) {                                                                         \
            ++g_failures;                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__                              \
                      << " EXPECT_TRUE(" #cond ")\n";                                          \
        }                                                                                      \
    } while (0)

#define EXPECT_FALSE(cond)                                                                     \
    do {                                                                                       \
        ++g_checks;                                                                            \
        if (cond) {                                                                             \
            ++g_failures;                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__                              \
                      << " EXPECT_FALSE(" #cond ")\n";                                         \
        }                                                                                      \
    } while (0)

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        ++g_checks;                                                                            \
        const auto& expected_value = (a);                                                      \
        const auto& actual_value = (b);                                                        \
        if (!(expected_value == actual_value)) {                                               \
            ++g_failures;                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__ << ' ' << #a << " == "       \
                      << #b << " : "                                                            \
                      << formatValue(expected_value) << " != "                                 \
                      << formatValue(actual_value) << '\n';                                    \
        }                                                                                      \
    } while (0)

#define EXPECT_NE(a, b)                                                                        \
    do {                                                                                       \
        ++g_checks;                                                                            \
        const auto& left_value = (a);                                                           \
        const auto& right_value = (b);                                                         \
        if (left_value == right_value) {                                                       \
            ++g_failures;                                                                       \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__ << ' ' << #a                 \
                      << " != " << #b << " : " << formatValue(left_value)                      \
                      << " unexpectedly equal\n";                                               \
        }                                                                                      \
    } while (0)

struct Recorder : Listener {
    struct Transition {
        Time at;
        uint64_t instance;
        InstanceState from;
        InstanceState to;
    };
    struct Dispatch {
        Time at;
        uint64_t request;
        uint64_t instance;
    };
    struct GraceArm {
        Time at;
        Time expires;
    };
    struct Scaling {
        Time at;
        int target;
        int created;
        int live;
    };

    std::vector<Transition> transitions;
    std::vector<uint64_t> queued_requests;
    std::vector<Dispatch> dispatches;
    std::vector<uint64_t> completed_requests;
    std::vector<uint64_t> timed_out_requests;
    std::vector<std::pair<Time, uint64_t>> rejected_requests;
    std::vector<GraceArm> grace_arms;
    std::vector<Time> grace_cancels;
    std::vector<Time> grace_expiries;
    std::vector<Scaling> scaling;

    void onInstanceTransition(Time at, uint64_t id, InstanceState from,
                              InstanceState to) override {
        transitions.push_back({at, id, from, to});
    }
    void onRequestQueued(Time /*at*/, uint64_t id) override {
        queued_requests.push_back(id);
    }
    void onRequestDispatched(Time at, uint64_t request,
                             uint64_t instance) override {
        dispatches.push_back({at, request, instance});
    }
    void onRequestCompleted(Time /*at*/, uint64_t id,
                            uint64_t /*instance*/) override {
        completed_requests.push_back(id);
    }
    void onRequestTimedOut(Time /*at*/, uint64_t id) override {
        timed_out_requests.push_back(id);
    }
    void onRequestRejected(Time at, uint64_t id, const char* /*reason*/) override {
        rejected_requests.push_back({at, id});
    }
    void onGraceArmed(Time at, Time expires) override {
        grace_arms.push_back({at, expires});
    }
    void onGraceCancelled(Time at, const char* /*reason*/) override {
        grace_cancels.push_back(at);
    }
    void onGraceExpired(Time at) override { grace_expiries.push_back(at); }
    void onScalingDecision(Time at, int target, int created, int live) override {
        scaling.push_back({at, target, created, live});
    }

    int countEdges(uint64_t id, InstanceState from, InstanceState to) const {
        int count = 0;
        for (const Transition& transition : transitions) {
            if (transition.instance == id && transition.from == from &&
                transition.to == to) {
                ++count;
            }
        }
        return count;
    }

    std::vector<InstanceState> chain(uint64_t id) const {
        std::vector<InstanceState> result;
        for (const Transition& transition : transitions) {
            if (transition.instance == id) {
                result.push_back(transition.to);
            }
        }
        return result;
    }

    int totalCreatedByScaling() const {
        int total = 0;
        for (const Scaling& decision : scaling) {
            total += decision.created;
        }
        return total;
    }
};

// Exhaustive accounting + red-line checks after every driver operation.
void checkInvariants(const FunctionScheduler& scheduler, const Config& config,
                     const char* context) {
    std::unordered_map<uint64_t, int> dispatched_by_instance;
    for (const auto& entry : scheduler.requests()) {
        const Request& request = entry.second;
        if (request.status == RequestStatus::Dispatched) {
            ++dispatched_by_instance[request.instance_id];
        }
    }

    int flight_sum = 0;
    for (const Instance& instance : scheduler.instances()) {
        EXPECT_TRUE(instance.in_flight >= 0);
        EXPECT_TRUE(instance.in_flight <= config.hard_concurrency);
        const auto found = dispatched_by_instance.find(instance.id);
        const int expected =
            (found == dispatched_by_instance.end()) ? 0 : found->second;
        EXPECT_EQ(instance.in_flight, expected);
        if (instance.state == InstanceState::Cold ||
            instance.state == InstanceState::Starting ||
            instance.state == InstanceState::Terminated) {
            EXPECT_EQ(instance.in_flight, 0);
        }
        flight_sum += instance.in_flight;
    }
    EXPECT_EQ(flight_sum, scheduler.totalInFlight());

    const std::vector<uint64_t> queued = scheduler.queuedIds();
    EXPECT_TRUE(static_cast<int>(queued.size()) <= config.queue_capacity);
    std::unordered_set<uint64_t> unique_ids;
    for (uint64_t id : queued) {
        const auto found = scheduler.requests().find(id);
        EXPECT_TRUE(found != scheduler.requests().end());
        if (found != scheduler.requests().end()) {
            EXPECT_EQ(found->second.status, RequestStatus::Queued);
        }
        EXPECT_TRUE(unique_ids.insert(id).second);
    }
    (void)context;
}

SubmitOptions serviceOptions(Time service_time) {
    SubmitOptions options;
    options.service_time = service_time;
    return options;
}

// ---------------------------------------------------------------------------
// 1) Thundering-herd coalescing precision: ceil(queued / soft), capped.
// ---------------------------------------------------------------------------
void test_coalescing_precision() {
    std::cout << "\n== test 1: thundering-herd coalescing precision ==\n";

    struct Case {
        int requests;
        int soft;
        int max_instances;
        int expected_instances;
    };
    const Case cases[] = {
        {1, 4, 16, 1},  {2, 4, 16, 1},  {3, 4, 16, 1},  {4, 4, 16, 1},
        {5, 4, 16, 2},  {7, 4, 16, 2},  {8, 4, 16, 2},  {9, 4, 16, 3},
        {16, 4, 16, 4}, {17, 4, 16, 5}, {20, 4, 10, 5}, {33, 4, 16, 9},
    };

    for (const Case& tc : cases) {
        Config config;
        config.soft_concurrency = tc.soft;
        config.hard_concurrency = tc.soft * 2;
        config.max_instances = tc.max_instances;
        config.queue_capacity = 2000;
        config.cold_start_duration = ms(1000);
        config.idle_grace_period = seconds(100);
        config.enable_warm_prediction = false;

        FunctionScheduler scheduler(config);
        Recorder recorder;
        scheduler.setListener(&recorder);
        scheduler.advanceTo(ms(0));

        for (int i = 0; i < tc.requests; ++i) {
            SubmitResult result = scheduler.submit();
            EXPECT_TRUE(result.accepted);
            EXPECT_TRUE(result.queued);
            EXPECT_EQ(result.instance_id, 0ULL);
        }

        checkInvariants(scheduler, config, "coalesce-burst");
        EXPECT_EQ(static_cast<int>(scheduler.instances().size()),
                  tc.expected_instances);
        EXPECT_EQ(recorder.totalCreatedByScaling(), tc.expected_instances);
        EXPECT_EQ(scheduler.queuedCount(), static_cast<std::size_t>(tc.requests));

        int cold_to_starting = 0;
        for (const Recorder::Transition& transition : recorder.transitions) {
            if (transition.from == InstanceState::Cold &&
                transition.to == InstanceState::Starting) {
                ++cold_to_starting;
            }
            if (transition.to == InstanceState::Starting) {
                EXPECT_EQ(transition.from, InstanceState::Cold);
            }
        }
        EXPECT_EQ(cold_to_starting, tc.expected_instances);
    }

    // Oversized backlog is truncated by max_instances, and the hard capacity
    // of the capped fleet still absorbs exactly max * hard requests.
    {
        Config config;
        config.soft_concurrency = 4;
        config.hard_concurrency = 8;
        config.max_instances = 6;
        config.queue_capacity = 500;
        config.cold_start_duration = ms(1000);
        config.queue_wait_timeout = seconds(100);
        config.idle_grace_period = seconds(100);
        config.enable_warm_prediction = false;

        FunctionScheduler scheduler(config);
        Recorder recorder;
        scheduler.setListener(&recorder);

        for (int i = 0; i < 100; ++i) {
            SubmitResult result = scheduler.submit();
            EXPECT_TRUE(result.accepted);
        }
        EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 6);
        EXPECT_EQ(recorder.totalCreatedByScaling(), 6);
        EXPECT_EQ(scheduler.queuedCount(), 100ULL);
        checkInvariants(scheduler, config, "cap-burst");

        scheduler.advanceTo(ms(1000)); // all six cold starts become Ready
        checkInvariants(scheduler, config, "cap-ready");
        EXPECT_EQ(scheduler.queuedCount(), 52ULL); // 100 - 6 * hard(8)
        int max_flight = 0;
        for (const Instance& instance : scheduler.instances()) {
            max_flight = std::max(max_flight, instance.in_flight);
        }
        EXPECT_TRUE(max_flight <= config.hard_concurrency);
    }
}

// ---------------------------------------------------------------------------
// 2) Soft-preferred / hard-spill routing and the absolute hard red line.
// ---------------------------------------------------------------------------
void test_tiered_routing_and_hard_limit() {
    std::cout << "\n== test 2: tiered routing and hard concurrency red line ==\n";

    Config config;
    config.soft_concurrency = 2;
    config.hard_concurrency = 4;
    config.max_instances = 8;
    config.queue_capacity = 200;
    config.cold_start_duration = ms(100);
    config.queue_wait_timeout = seconds(100);
    config.idle_grace_period = seconds(100);
    config.enable_warm_prediction = false;

    FunctionScheduler scheduler(config);
    Recorder recorder;
    scheduler.setListener(&recorder);
    scheduler.advanceTo(ms(0));

    for (int i = 0; i < 30; ++i) {
        EXPECT_TRUE(scheduler.submit().accepted);
    }
    EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 8);
    EXPECT_EQ(scheduler.queuedCount(), 30ULL);

    scheduler.advanceTo(ms(100));
    checkInvariants(scheduler, config, "routing-ready");

    // Readiness events are processed in id order; each newly Ready instance
    // immediately drains the queue through soft then hard tiers. The exact
    // deterministic load vector is [4 x7, 2] (30 requests, hard = 4).
    std::vector<int> loads;
    int max_flight = 0;
    for (const Instance& instance : scheduler.instances()) {
        loads.push_back(instance.in_flight);
        max_flight = std::max(max_flight, instance.in_flight);
    }
    EXPECT_EQ(loads, std::vector<int>({4, 4, 4, 4, 4, 4, 4, 2}));
    EXPECT_EQ(max_flight, 4);
    EXPECT_EQ(scheduler.totalInFlight(), 30);
    EXPECT_EQ(scheduler.queuedCount(), 0ULL);
    EXPECT_EQ(static_cast<int>(recorder.dispatches.size()), 30);

    // Free one slot on the lightest instance (id 8, load 2 -> 1).
    uint64_t light_request = 0;
    for (const auto& entry : scheduler.requests()) {
        const Request& request = entry.second;
        if (request.instance_id == 8 &&
            request.status == RequestStatus::Dispatched) {
            light_request = request.id;
            break;
        }
    }
    EXPECT_TRUE(light_request != 0);
    scheduler.advanceTo(ms(200));
    scheduler.completeRequest(light_request);
    EXPECT_EQ(scheduler.instances()[7].in_flight, 1);
    checkInvariants(scheduler, config, "after-complete");

    // First new request uses the soft-preferred lightest Ready instance (id 8).
    SubmitResult first = scheduler.submit();
    EXPECT_TRUE(first.routed);
    EXPECT_EQ(first.instance_id, 8ULL);
    EXPECT_EQ(scheduler.instances()[7].in_flight, 2);

    // Second request finds no Ready instance below soft (id 8 now at soft=2),
    // so it spills into the hard tier and still picks the lightest (id 8).
    SubmitResult second = scheduler.submit();
    EXPECT_TRUE(second.routed);
    EXPECT_EQ(second.instance_id, 8ULL);
    EXPECT_EQ(scheduler.instances()[7].in_flight, 3);
    for (const Instance& instance : scheduler.instances()) {
        EXPECT_TRUE(instance.in_flight <= config.hard_concurrency);
    }
    checkInvariants(scheduler, config, "hard-spill");
}

// Deterministic seeded interleaving of arrivals, timeouts and auto
// completions; invariants (including the hard line) are checked every step.
void test_deterministic_soak() {
    std::cout << "\n== test 3: deterministic interleaved soak ==\n";

    Config config;
    // Overloaded but bounded fleet: hard capacity 4*3=12 while the seeded
    // arrival stream demands far more, so queues, timeouts and rejections
    // are all exercised deterministically on every run.
    config.soft_concurrency = 2;
    config.hard_concurrency = 3;
    config.max_instances = 4;
    config.queue_capacity = 40;
    config.queue_wait_timeout = ms(200);
    config.cold_start_duration = ms(120);
    config.idle_grace_period = ms(5000);
    config.rate_window = ms(500);
    config.ewma_alpha = 0.6;
    config.warm_redundancy = 0;
    config.enable_warm_prediction = true;

    FunctionScheduler scheduler(config);
    Recorder recorder;
    scheduler.setListener(&recorder);

    std::mt19937_64 rng(0x5EED1234ULL);
    Time clock = 0;
    scheduler.advanceTo(clock);

    uint64_t accepted = 0;
    for (int step = 0; step < 2500; ++step) {
        clock += ms(1 + static_cast<Time>(rng() % 20));
        scheduler.advanceTo(clock);

        if (static_cast<int>(rng() % 10) < 8) {
            SubmitOptions options;
            options.service_time = ms(100 + static_cast<Time>(rng() % 900));
            options.queue_timeout =
                ms(50 + static_cast<Time>(rng() % 300));
            SubmitResult result = scheduler.submit(options);
            if (result.accepted) {
                ++accepted;
            }
        }
        checkInvariants(scheduler, config, "soak-step");
    }

    // Drain every scheduled completion / timeout / grace event.
    scheduler.advanceTo(clock + seconds(60));
    checkInvariants(scheduler, config, "soak-final");

    int terminal = 0;
    for (const auto& entry : scheduler.requests()) {
        const Request& request = entry.second;
        EXPECT_TRUE(request.status == RequestStatus::Completed ||
                    request.status == RequestStatus::TimedOut ||
                    request.status == RequestStatus::Rejected);
        if (request.status != RequestStatus::Queued &&
            request.status != RequestStatus::Dispatched) {
            ++terminal;
        }
    }
    EXPECT_EQ(terminal, static_cast<int>(scheduler.requests().size()));
    EXPECT_EQ(static_cast<int>(recorder.dispatches.size()),
              static_cast<int>(scheduler.stats().completed +
                               scheduler.totalInFlight()));
    EXPECT_TRUE(scheduler.stats().timed_out > 0);
    EXPECT_TRUE(scheduler.stats().cold_starts > 0);
    std::cout << "    soak accepted=" << accepted
              << " completed=" << scheduler.stats().completed
              << " timed_out=" << scheduler.stats().timed_out
              << " rejected=" << scheduler.stats().rejected
              << " cold_starts=" << scheduler.stats().cold_starts << '\n';
}

// ---------------------------------------------------------------------------
// 4) Queue timeout releases slots immediately and recomputes cold demand.
// ---------------------------------------------------------------------------
void test_queue_timeout_reclamation() {
    std::cout << "\n== test 4: queue timeout slot reclamation ==\n";

    // (a) A full bounded queue rejects arrivals; mass timeout frees slots and
    //     a later arrival is accepted again. Pending cold slots are not
    //     duplicated by the recomputed target.
    {
        Config config;
        config.soft_concurrency = 2;
        config.hard_concurrency = 2;
        config.max_instances = 10;
        config.queue_capacity = 3;
        config.queue_wait_timeout = ms(1000);
        config.cold_start_duration = ms(10000);
        config.idle_grace_period = seconds(100);
        config.enable_warm_prediction = false;

        FunctionScheduler scheduler(config);
        Recorder recorder;
        scheduler.setListener(&recorder);
        scheduler.advanceTo(ms(0));

        EXPECT_TRUE(scheduler.submit().accepted); // request 1
        EXPECT_TRUE(scheduler.submit().accepted); // request 2
        EXPECT_TRUE(scheduler.submit().accepted); // request 3
        EXPECT_EQ(scheduler.queuedCount(), 3ULL);
        EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 2);

        scheduler.advanceTo(ms(100));
        SubmitResult blocked = scheduler.submit(); // request 4
        EXPECT_FALSE(blocked.accepted); // bounded queue full -> rejected
        EXPECT_FALSE(blocked.queued);
        EXPECT_EQ(blocked.reject_reason != nullptr, true);
        EXPECT_EQ(scheduler.stats().rejected, 1ULL);
        EXPECT_EQ(scheduler.queuedCount(), 3ULL);
        checkInvariants(scheduler, config, "queue-full");

        scheduler.advanceTo(ms(1000)); // all three deadlines fire
        EXPECT_EQ(scheduler.queuedCount(), 0ULL);
        EXPECT_EQ(scheduler.stats().timed_out, 3ULL);
        EXPECT_EQ(recorder.timed_out_requests.size(), 3U);
        checkInvariants(scheduler, config, "after-timeout");

        scheduler.advanceTo(ms(1100));
        SubmitOptions later;
        later.queue_timeout = ms(5000);
        SubmitResult admitted = scheduler.submit(later);
        EXPECT_TRUE(admitted.accepted);
        EXPECT_TRUE(admitted.queued);
        EXPECT_EQ(scheduler.queuedCount(), 1ULL);
        // ceil(1 / soft=2) = 1 target, but two Starting slots already live:
        // the recompute must not create a redundant third slot.
        EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 2);
        EXPECT_EQ(recorder.totalCreatedByScaling(), 2);
        checkInvariants(scheduler, config, "after-readmit");
    }

    // (b) Timeout of the whole backlog before cold readiness must lower the
    //     required cold count for the next wave (no over-creation).
    {
        Config config;
        config.soft_concurrency = 2;
        config.hard_concurrency = 2;
        config.max_instances = 10;
        config.queue_capacity = 10;
        config.queue_wait_timeout = ms(400);
        config.cold_start_duration = ms(1000);
        config.idle_grace_period = seconds(100);
        config.enable_warm_prediction = false;

        FunctionScheduler scheduler(config);
        Recorder recorder;
        scheduler.setListener(&recorder);

        for (int i = 0; i < 4; ++i) {
            EXPECT_TRUE(scheduler.submit().queued);
        }
        EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 2);

        scheduler.advanceTo(ms(400)); // backlog times out en masse
        EXPECT_EQ(scheduler.stats().timed_out, 4ULL);
        EXPECT_EQ(scheduler.queuedCount(), 0ULL);
        for (const auto& entry : scheduler.requests()) {
            EXPECT_EQ(entry.second.status, RequestStatus::TimedOut);
        }

        scheduler.advanceTo(ms(600));
        SubmitOptions one;
        one.queue_timeout = ms(5000);
        SubmitResult next = scheduler.submit(one);
        EXPECT_TRUE(next.queued);
        EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 2);

        scheduler.advanceTo(ms(1000)); // original two cold starts become Ready
        checkInvariants(scheduler, config, "recompute-ready");
        EXPECT_EQ(scheduler.queuedCount(), 0ULL);
        const Request& served = scheduler.requests().at(next.request_id);
        EXPECT_EQ(served.status, RequestStatus::Dispatched);
        EXPECT_EQ(served.instance_id, 1ULL);
    }

    // (c) Per-request independent wait timeout lines fire at their own deadlines.
    {
        Config config;
        config.soft_concurrency = 1;
        config.hard_concurrency = 1;
        config.max_instances = 4;
        config.queue_capacity = 16;
        config.cold_start_duration = seconds(100); // never ready in scenario
        config.idle_grace_period = seconds(100);
        config.enable_warm_prediction = false;

        FunctionScheduler scheduler(config);
        Recorder recorder;
        scheduler.setListener(&recorder);

        SubmitOptions fast;
        fast.queue_timeout = ms(100);
        SubmitOptions slow;
        slow.queue_timeout = ms(300);
        uint64_t fast_id = scheduler.submit(fast).request_id;
        uint64_t slow_id = scheduler.submit(slow).request_id;

        scheduler.advanceTo(ms(100));
        EXPECT_EQ(recorder.timed_out_requests, std::vector<uint64_t>{fast_id});
        EXPECT_EQ(scheduler.queuedCount(), 1ULL);

        scheduler.advanceTo(ms(300));
        const std::vector<uint64_t> expected_timeouts{fast_id, slow_id};
        EXPECT_EQ(recorder.timed_out_requests, expected_timeouts);
        EXPECT_EQ(scheduler.queuedCount(), 0ULL);
    }
}

// ---------------------------------------------------------------------------
// 5) Idle grace countdown is armed at double-zero and cancelled by arrivals.
// ---------------------------------------------------------------------------
void test_grace_cancel() {
    std::cout << "\n== test 5: idle grace cancellation ==\n";

    Config config;
    config.soft_concurrency = 2;
    config.hard_concurrency = 4;
    config.max_instances = 4;
    config.queue_capacity = 32;
    config.cold_start_duration = ms(500);
    config.queue_wait_timeout = seconds(10);
    config.idle_grace_period = ms(2000);
    config.enable_warm_prediction = false;

    FunctionScheduler scheduler(config);
    Recorder recorder;
    scheduler.setListener(&recorder);
    scheduler.advanceTo(ms(0));

    scheduler.submit(serviceOptions(ms(100))); // requests 1,2
    scheduler.submit(serviceOptions(ms(100)));
    EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 1);

    scheduler.advanceTo(ms(500)); // cold Ready; both requests dispatched
    EXPECT_EQ(scheduler.readyCount(), 1);
    EXPECT_EQ(scheduler.totalInFlight(), 2);

    scheduler.advanceTo(ms(600)); // completions -> double zero -> grace armed
    EXPECT_EQ(recorder.grace_arms.size(), 1U);
    EXPECT_EQ(recorder.grace_arms[0].at, ms(600));
    EXPECT_EQ(recorder.grace_arms[0].expires, ms(2600));
    EXPECT_TRUE(scheduler.graceActive());

    scheduler.advanceTo(ms(2000)); // still inside the countdown
    EXPECT_TRUE(scheduler.graceActive());
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Ready);
    EXPECT_EQ(recorder.grace_expiries.size(), 0U);

    // Any arrival inside the window immediately aborts scale-down.
    SubmitResult late = scheduler.submit(serviceOptions(ms(100)));
    EXPECT_TRUE(late.routed);
    EXPECT_EQ(late.instance_id, 1ULL);
    EXPECT_EQ(recorder.grace_cancels.size(), 1U);
    EXPECT_EQ(recorder.grace_cancels[0], ms(2000));
    EXPECT_FALSE(scheduler.graceActive());

    // Cross the ORIGINAL expiry (2600): the superseded timer must be a no-op;
    // the late request completed at 2100 and re-armed a fresh grace at 4100.
    scheduler.advanceTo(ms(2700));
    EXPECT_EQ(recorder.grace_expiries.size(), 0U);
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Ready);
    EXPECT_TRUE(scheduler.graceActive());
    EXPECT_EQ(recorder.grace_arms.size(), 2U);
    EXPECT_EQ(recorder.grace_arms[1].expires, ms(4100));

    scheduler.advanceTo(ms(4200)); // fresh grace expires -> drain -> terminate
    EXPECT_EQ(recorder.grace_expiries.size(), 1U);
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Terminated);
    EXPECT_EQ(recorder.chain(1),
              std::vector<InstanceState>({InstanceState::Starting,
                                          InstanceState::Ready,
                                          InstanceState::Draining,
                                          InstanceState::Terminated}));
    checkInvariants(scheduler, config, "grace-cancel-end");
}

// ---------------------------------------------------------------------------
// 6) Grace expiry performs scale-to-zero with the full five-state chain, and
//    post-zero traffic cold-starts fresh instance ids.
// ---------------------------------------------------------------------------
void test_grace_expiry_scale_to_zero_restart() {
    std::cout << "\n== test 6: grace expiry scale-to-zero and restart ==\n";

    Config config;
    config.soft_concurrency = 2;
    config.hard_concurrency = 2;
    config.max_instances = 4;
    config.queue_capacity = 32;
    config.cold_start_duration = ms(300);
    config.queue_wait_timeout = seconds(10);
    config.idle_grace_period = ms(1000);
    config.enable_warm_prediction = false;

    FunctionScheduler scheduler(config);
    Recorder recorder;
    scheduler.setListener(&recorder);

    scheduler.submit(serviceOptions(ms(50)));
    scheduler.submit(serviceOptions(ms(50)));
    scheduler.advanceTo(ms(300)); // Ready + dispatch; completions at 350
    scheduler.advanceTo(ms(350)); // idle -> grace expires at 1350
    EXPECT_TRUE(scheduler.graceActive());

    scheduler.advanceTo(ms(1400));
    EXPECT_EQ(recorder.grace_expiries.size(), 1U);
    EXPECT_EQ(scheduler.liveCount(), 0);
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Terminated);
    EXPECT_EQ(recorder.countEdges(1, InstanceState::Ready,
                                  InstanceState::Draining),
              1);
    EXPECT_EQ(recorder.countEdges(1, InstanceState::Draining,
                                  InstanceState::Terminated),
              1);
    checkInvariants(scheduler, config, "scale-to-zero");

    // New traffic after full zero must not resurrect the terminated instance.
    SubmitResult restart = scheduler.submit();
    EXPECT_TRUE(restart.queued);
    EXPECT_EQ(restart.instance_id, 0ULL);
    EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 2);
    EXPECT_EQ(scheduler.instances()[1].id, 2ULL);
    scheduler.advanceTo(ms(1700));
    EXPECT_EQ(scheduler.instances()[1].state, InstanceState::Ready);
    // The fresh cold start becomes Ready and immediately serves the restart
    // request (external completion mode keeps it Dispatched in flight).
    EXPECT_EQ(scheduler.queuedCount(), 0ULL);
    EXPECT_EQ(scheduler.totalInFlight(), 1);
    const Request& restart_request = scheduler.requests().at(restart.request_id);
    EXPECT_EQ(restart_request.status, RequestStatus::Dispatched);
    EXPECT_EQ(restart_request.instance_id, 2ULL);
    checkInvariants(scheduler, config, "restart");
}

// ---------------------------------------------------------------------------
// 7) Graceful drain: Draining rejects new traffic; in-flight requests finish
//    before Terminated; new arrivals are served by fresh cold slots.
// ---------------------------------------------------------------------------
void test_graceful_drain_inflight() {
    std::cout << "\n== test 7: graceful drain with in-flight requests ==\n";

    Config config;
    config.soft_concurrency = 2;
    config.hard_concurrency = 4;
    config.max_instances = 4;
    config.queue_capacity = 32;
    config.cold_start_duration = ms(100);
    config.queue_wait_timeout = seconds(60);
    config.idle_grace_period = ms(5000);
    config.enable_warm_prediction = false;

    FunctionScheduler scheduler(config);
    Recorder recorder;
    scheduler.setListener(&recorder);
    scheduler.advanceTo(ms(0));

    uint64_t r1 = scheduler.submit().request_id; // external completion mode
    uint64_t r2 = scheduler.submit().request_id;
    scheduler.advanceTo(ms(100)); // instance 1 Ready, both dispatched
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Ready);
    EXPECT_EQ(scheduler.instances()[0].in_flight, 2);

    scheduler.advanceTo(ms(200));
    EXPECT_EQ(scheduler.beginDrain(), 1);
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Draining);
    EXPECT_EQ(scheduler.instances()[0].in_flight, 2);
    EXPECT_EQ(recorder.countEdges(1, InstanceState::Ready,
                                  InstanceState::Draining),
              1);

    // New arrival sees no Ready pool: it queues and triggers a fresh slot.
    scheduler.advanceTo(ms(300));
    SubmitResult r3_result = scheduler.submit();
    const uint64_t r3 = r3_result.request_id;
    EXPECT_TRUE(r3_result.queued);
    EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 2);
    EXPECT_EQ(scheduler.instances()[1].state, InstanceState::Starting);

    scheduler.advanceTo(ms(400)); // instance 2 Ready serves r3
    EXPECT_EQ(scheduler.instances()[1].state, InstanceState::Ready);
    EXPECT_EQ(scheduler.instances()[1].in_flight, 1);
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Draining);
    EXPECT_EQ(scheduler.instances()[0].in_flight, 2);

    // No dispatch ever targeted the Draining instance after the drain edge.
    for (const Recorder::Dispatch& dispatch : recorder.dispatches) {
        if (dispatch.request == r3) {
            EXPECT_EQ(dispatch.instance, 2ULL);
        } else {
            EXPECT_EQ(dispatch.instance, 1ULL);
        }
    }

    scheduler.advanceTo(ms(500));
    scheduler.completeRequest(r1);
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Draining);
    EXPECT_EQ(scheduler.instances()[0].in_flight, 1);
    checkInvariants(scheduler, config, "drain-one-left");

    scheduler.advanceTo(ms(600));
    scheduler.completeRequest(r2); // last in-flight on the draining instance
    EXPECT_EQ(scheduler.instances()[0].state, InstanceState::Terminated);
    EXPECT_EQ(recorder.countEdges(1, InstanceState::Draining,
                                  InstanceState::Terminated),
              1);
    checkInvariants(scheduler, config, "drain-reaped");

    // The new instance still serves r3; after it completes the normal grace
    // path drains and terminates it too.
    scheduler.advanceTo(ms(700));
    scheduler.completeRequest(r3);
    EXPECT_TRUE(scheduler.graceActive());
    scheduler.advanceTo(ms(5800));
    EXPECT_EQ(scheduler.instances()[1].state, InstanceState::Terminated);
    EXPECT_EQ(recorder.grace_expiries.size(), 1U);
    checkInvariants(scheduler, config, "drain-end");
}

// ---------------------------------------------------------------------------
// 8) EWMA arrival-rate predictor drives proactive warm redundancy.
// ---------------------------------------------------------------------------
void test_warm_prediction() {
    std::cout << "\n== test 8: EWMA warm-pool prediction ==\n";

    // Exact smoothing check: alpha = 0.5, four instantaneous window samples
    // of 1,2,3,4 arrivals over a 1s window yield 3.125 arrivals/window.
    {
        Config config;
        config.rate_window = seconds(1);
        config.ewma_alpha = 0.5;
        config.enable_warm_prediction = false;
        config.queue_capacity = 64;
        FunctionScheduler scheduler(config);
        for (int i = 0; i < 4; ++i) {
            scheduler.submit();
        }
        const double rate = scheduler.estimatedRatePerNs();
        EXPECT_TRUE(std::fabs(rate - 3.125e-9) < 1e-18);
    }

    // Formula check with alpha = 1 (EWMA equals short-window rate):
    // soft=2, T_cold=1s, burst=6 at t=1s -> predicted = ceil(6/2) = 3,
    // target = 3 + warm_redundancy(1) = 4 instances.
    {
        Config config;
        config.soft_concurrency = 2;
        config.hard_concurrency = 4;
        config.max_instances = 8;
        config.min_warm_instances = 2;
        config.queue_capacity = 100;
        config.cold_start_duration = seconds(1);
        config.rate_window = seconds(1);
        config.ewma_alpha = 1.0;
        config.warm_redundancy = 1;
        config.idle_grace_period = seconds(100);
        config.enable_warm_prediction = true;

        FunctionScheduler scheduler(config);
        Recorder recorder;
        scheduler.setListener(&recorder);
        EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 2);

        scheduler.advanceTo(seconds(1)); // baseline warm pair becomes Ready
        EXPECT_EQ(scheduler.readyCount(), 2);

        for (int i = 0; i < 6; ++i) {
            SubmitResult result = scheduler.submit();
            EXPECT_TRUE(result.routed); // hard total 8 >= 6
        }
        EXPECT_EQ(scheduler.queuedCount(), 0ULL);
        EXPECT_TRUE(std::fabs(scheduler.estimatedRatePerNs() - 6.0e-9) < 1e-18);
        EXPECT_EQ(recorder.scaling.back().target, 4);
        EXPECT_EQ(recorder.totalCreatedByScaling(), 2); // proactive pair
        EXPECT_EQ(scheduler.stats().cold_starts, 4ULL); // 2 baseline + 2 warm
        EXPECT_EQ(static_cast<int>(scheduler.instances().size()), 4);

        scheduler.advanceTo(seconds(2)); // proactive slots become Ready
        EXPECT_EQ(scheduler.readyCount(), 4);
        checkInvariants(scheduler, config, "warm-prediction");
    }
}

// ---------------------------------------------------------------------------
// 9) Gateway registry keeps per-function state machines isolated.
// ---------------------------------------------------------------------------
void test_gateway_isolation() {
    std::cout << "\n== test 9: multi-function gateway isolation ==\n";

    Config config;
    config.soft_concurrency = 1;
    config.hard_concurrency = 1;
    config.max_instances = 2;
    config.cold_start_duration = ms(100);
    config.enable_warm_prediction = false;
    config.idle_grace_period = seconds(100);

    Gateway gateway(config);
    FunctionScheduler& alpha = gateway.function("alpha", config);
    FunctionScheduler& beta = gateway.function("beta", config);
    EXPECT_EQ(gateway.size(), 2U);
    EXPECT_EQ(gateway.find("alpha"), &alpha);
    EXPECT_EQ(gateway.find("missing"), nullptr);

    gateway.advanceTo(ms(0));
    alpha.submit();
    beta.submit();
    EXPECT_EQ(alpha.instances()[0].id, 1ULL);
    EXPECT_EQ(beta.instances()[0].id, 1ULL);
    EXPECT_NE(&alpha, &beta);

    gateway.advanceTo(ms(100));
    EXPECT_EQ(alpha.readyCount(), 1);
    EXPECT_EQ(beta.readyCount(), 1);
    EXPECT_EQ(alpha.totalInFlight(), 1);
    EXPECT_EQ(beta.totalInFlight(), 1);
}

} // namespace

int main() {
    std::cout << "fgw core: deterministic discrete-event test suite (C++17)\n";
    test_coalescing_precision();
    test_tiered_routing_and_hard_limit();
    test_deterministic_soak();
    test_queue_timeout_reclamation();
    test_grace_cancel();
    test_grace_expiry_scale_to_zero_restart();
    test_graceful_drain_inflight();
    test_warm_prediction();
    test_gateway_isolation();

    std::cout << "\n====================================================\n";
    std::cout << "checks=" << g_checks << " failures=" << g_failures << '\n';
    if (g_failures == 0) {
        std::cout << "ALL TESTS PASSED\n";
    } else {
        std::cout << "TESTS FAILED\n";
    }
    return g_failures == 0 ? 0 : 1;
}
