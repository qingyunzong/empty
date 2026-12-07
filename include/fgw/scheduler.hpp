#pragma once

#include "fgw/config.hpp"
#include "fgw/listener.hpp"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace fgw {

struct Instance {
    uint64_t id = 0;
    InstanceState state = InstanceState::Cold;
    // Number of dispatched requests not yet completed on this instance.
    int in_flight = 0;
    Time created_at = 0;
    Time state_since = 0;
    Time ready_at = 0;
};

struct Request {
    uint64_t id = 0;
    RequestStatus status = RequestStatus::Queued;
    Time arrived_at = 0;
    // Independent queue timeout line.
    Time deadline = 0;
    // > 0: the scheduler auto-schedules a completion at dispatch + service_time.
    // 0: the embedded host reports completion via completeRequest().
    Time service_time = 0;
    Time dispatched_at = 0;
    Time finished_at = 0;
    uint64_t instance_id = 0;
};

struct SubmitOptions {
    // 0 lets the scheduler allocate a deterministic id.
    uint64_t id = 0;
    // < 0 uses Config::queue_wait_timeout.
    Time queue_timeout = -1;
    Time service_time = 0;
};

struct SubmitResult {
    uint64_t request_id = 0;
    bool accepted = false;
    bool queued = false;
    bool routed = false;
    uint64_t instance_id = 0;
    const char* reject_reason = nullptr;
};

struct Stats {
    uint64_t submitted = 0;
    uint64_t routed_immediately = 0;
    uint64_t dispatched_from_queue = 0;
    uint64_t queued = 0;
    uint64_t completed = 0;
    uint64_t timed_out = 0;
    uint64_t rejected = 0;
    uint64_t cold_starts = 0;
    uint64_t grace_arms = 0;
    uint64_t grace_cancels = 0;
    uint64_t grace_expiries = 0;
};

// Per-function scheduling core. The class is single-threaded by design:
// a gateway adapter serializes submit/complete/advance calls (or protects the
// instance with a mutex). All timing comes from the explicit virtual clock.
class FunctionScheduler {
public:
    explicit FunctionScheduler(Config config = Config{},
                              Listener* listener = nullptr);
    ~FunctionScheduler();

    FunctionScheduler(const FunctionScheduler&) = delete;
    FunctionScheduler& operator=(const FunctionScheduler&) = delete;

    void setListener(Listener* listener);

    Time now() const;
    const Config& config() const;
    const Stats& stats() const;
    const std::vector<Instance>& instances() const;
    const std::unordered_map<uint64_t, Request>& requests() const;

    // FIFO snapshot of currently queued request ids.
    std::vector<uint64_t> queuedIds() const;
    std::size_t queuedCount() const;
    int totalInFlight() const;
    int readyCount() const;
    // Instances not yet Terminated (includes Draining).
    int liveCount() const;
    bool graceActive() const;
    // Current EWMA arrival rate in requests per nanosecond.
    double estimatedRatePerNs() const;

    // Inject an arrival at the current virtual time.
    SubmitResult submit(const SubmitOptions& options = SubmitOptions{});

    // Report that a previously dispatched request finished (embedded mode).
    void completeRequest(uint64_t request_id);

    // Move every currently Ready instance to Draining (gateway shutdown /
    // administrative scale-down). Draining instances finish in-flight
    // requests and only then reach Terminated; new arrivals are routed to
    // other Ready/newly cold-started instances.
    int beginDrain();

    // Process every timed event with timestamp <= target_time, advancing the
    // monotonic virtual clock to target_time. Throws if time goes backwards.
    void advanceTo(Time target_time);
    void advanceBy(Time delta);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace fgw
