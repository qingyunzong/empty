// Deterministic DES walkthrough of the fgw core:
//   pulse burst -> coalesced cold starts -> soft/hard routing ->
//   queue overflow timeout reclamation -> idle grace cancellation ->
//   grace expiry drain -> Terminated.
//
// Build: cmake -S . -B build && cmake --build build && ./build/fgw_demo

#include "fgw/scheduler.hpp"

#include <cstdint>
#include <iostream>
#include <string>

using namespace fgw;

namespace {

std::string msLabel(Time time_ns) {
    return std::to_string(time_ns / 1000000) + "ms";
}

class PrintingListener : public Listener {
public:
    void onInstanceTransition(Time at, uint64_t id, InstanceState from,
                              InstanceState to) override {
        std::cout << "  [" << msLabel(at) << "] instance#" << id << ' '
                  << instanceStateName(from) << " -> "
                  << instanceStateName(to) << '\n';
    }
    void onRequestQueued(Time at, uint64_t id) override {
        std::cout << "  [" << msLabel(at) << "] request#" << id
                  << " queued (bounded proxy queue)\n";
    }
    void onRequestDispatched(Time at, uint64_t req, uint64_t inst) override {
        std::cout << "  [" << msLabel(at) << "] request#" << req
                  << " dispatched to instance#" << inst << '\n';
    }
    void onRequestCompleted(Time at, uint64_t req, uint64_t inst) override {
        std::cout << "  [" << msLabel(at) << "] request#" << req
                  << " completed on instance#" << inst << '\n';
    }
    void onRequestTimedOut(Time at, uint64_t req) override {
        std::cout << "  [" << msLabel(at) << "] request#" << req
                  << " QUEUE TIMEOUT -> slot released, scaling recomputed\n";
    }
    void onRequestRejected(Time at, uint64_t req, const char* reason) override {
        std::cout << "  [" << msLabel(at) << "] request#" << req
                  << " rejected: " << reason << '\n';
    }
    void onGraceArmed(Time at, Time expires) override {
        std::cout << "  [" << msLabel(at) << "] idle grace armed, expires at "
                  << msLabel(expires) << '\n';
    }
    void onGraceCancelled(Time at, const char* reason) override {
        std::cout << "  [" << msLabel(at) << "] idle grace CANCELLED ("
                  << reason << ")\n";
    }
    void onGraceExpired(Time at) override {
        std::cout << "  [" << msLabel(at) << "] grace expired -> Draining\n";
    }
    void onScalingDecision(Time at, int target, int created,
                           int live) override {
        if (created > 0) {
            std::cout << "  [" << msLabel(at) << "] coalesced scaling: target="
                      << target << " live=" << live << " created=" << created
                      << " cold slot(s)\n";
        }
    }
};

} // namespace

int main() {
    Config config;
    config.soft_concurrency = 3;
    config.hard_concurrency = 6;
    config.max_instances = 5;
    config.queue_capacity = 32;
    config.queue_wait_timeout = ms(3000);
    config.cold_start_duration = ms(1200);
    config.idle_grace_period = ms(2500);
    config.rate_window = ms(500);
    config.ewma_alpha = 0.5;
    config.warm_redundancy = 1;
    // The walkthrough isolates reactive coalescing/drain semantics; the EWMA
    // warm predictor is exercised by tests/test_scheduler.cpp test 8.
    config.enable_warm_prediction = false;

    std::cout << "=== fgw deterministic DES demo ===\n";
    FunctionScheduler scheduler(config);
    PrintingListener listener;
    scheduler.setListener(&listener);

    std::cout << "\n--- phase 1: pulse of 10 requests at t=0 (soft=3) ---\n";
    scheduler.advanceTo(ms(0));
    for (int i = 0; i < 10; ++i) {
        SubmitOptions options;
        options.service_time = ms(300 + (i % 5) * 90);
        scheduler.submit(options);
    }
    std::cout << "    => instances created: " << scheduler.instances().size()
              << " (coalesced ceil(10/3)=" << (10 + 3 - 1) / 3 << ")\n";

    std::cout << "\n--- phase 2: cold readiness and pulse completions ---\n";
    scheduler.advanceTo(ms(2600));

    std::cout << "\n--- phase 3: saturated wave of 30 at t=2600; 24 fill the\n"
                 "    hard fleet (4 instances x hard=6), 6 overflow to queue ---\n";
    for (int i = 0; i < 30; ++i) {
        SubmitOptions options;
        options.queue_timeout = ms(350);
        options.service_time = ms(8000);
        scheduler.submit(options);
    }

    std::cout << "\n--- phase 4: advance past the 350ms queue timeout line ---\n";
    scheduler.advanceTo(ms(3000));

    std::cout << "\n--- phase 5: long wave completes; grace arms; a late\n"
                 "    arrival inside the window cancels scale-down ---\n";
    scheduler.advanceTo(ms(12000));
    std::cout << "    grace active before late arrival: "
              << (scheduler.graceActive() ? "yes" : "no") << '\n';
    SubmitOptions late;
    late.service_time = ms(200);
    scheduler.submit(late);

    std::cout << "\n--- phase 6: advance through the fresh grace expiry ---\n";
    scheduler.advanceTo(ms(20000));

    const Stats& stats = scheduler.stats();
    std::cout << "\n=== demo summary ===\n";
    std::cout << "submitted=" << stats.submitted
              << " routed_immediately=" << stats.routed_immediately
              << " from_queue=" << stats.dispatched_from_queue
              << " completed=" << stats.completed
              << " timed_out=" << stats.timed_out
              << " rejected=" << stats.rejected
              << " cold_starts=" << stats.cold_starts << '\n';
    std::cout << "final live instances=" << scheduler.liveCount()
              << " (expected 0)\n";
    return scheduler.liveCount() == 0 ? 0 : 1;
}
