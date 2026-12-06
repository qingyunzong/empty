#include "reduction_scheduler/scheduler.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace reduction_scheduler;
using Clock = std::chrono::steady_clock;

class TestFailure : public std::runtime_error {
public:
    explicit TestFailure(const std::string &message)
        : std::runtime_error(message) {}
};

void check(bool condition, const std::string &message) {
    if (!condition) {
        throw TestFailure(message);
    }
}

std::uint64_t wall_nanoseconds() {
    const auto value = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           Clock::now().time_since_epoch())
                           .count();
    return static_cast<std::uint64_t>(value);
}

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return predicate();
}

SchedulerConfig base_config(std::size_t workers) {
    SchedulerConfig config;
    config.worker_count = workers;
    config.reduction_budget = 64;
    config.enable_work_stealing = false;
    config.enable_migration_balancing = false;
    return config;
}

void test_weighted_normal_low() {
    constexpr int normal_count = 8;
    constexpr int target_low_slices = 400;

    SchedulerConfig config = base_config(1);
    Scheduler scheduler(config);

    std::atomic<int> low_turns{0};
    std::vector<ActorId> actor_ids;
    actor_ids.reserve(normal_count + 1);

    for (int i = 0; i < normal_count; ++i) {
        ActorOptions options;
        options.priority = Priority::NORMAL;
        actor_ids.push_back(scheduler.spawn_on(
            0, options, [&low_turns](ActorContext &context) {
                if (low_turns.load(std::memory_order_acquire) >=
                    target_low_slices) {
                    context.finish();
                    return;
                }
                while (context.consume(1)) {
                }
            }));
    }

    ActorOptions low_options;
    low_options.priority = Priority::LOW;
    const ActorId low_id = scheduler.spawn_on(
        0, low_options, [&low_turns](ActorContext &context) {
            while (context.consume(1)) {
            }
            const int completed =
                low_turns.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (completed >= target_low_slices) {
                context.finish();
            }
        });
    actor_ids.push_back(low_id);

    check(scheduler.wait_for_completion(std::chrono::milliseconds(5000)),
          "weighted actors did not finish");
    check(scheduler.stats().exited == actor_ids.size(),
          "not every weighted actor exited");

    std::uint64_t normal_slices = 0;
    std::uint64_t low_slices = 0;
    for (ActorId id : actor_ids) {
        const auto stats = scheduler.process_stats(id);
        check(stats.has_value(), "missing process statistics");
        if (stats->priority == Priority::LOW) {
            low_slices = stats->slices;
        } else {
            normal_slices += stats->slices;
        }
    }

    check(low_slices == static_cast<std::uint64_t>(target_low_slices),
          "LOW actor did not receive exactly its scheduled turns");
    const double share =
        static_cast<double>(low_slices) /
        static_cast<double>(low_slices + normal_slices);
    check(share > 0.105 && share < 0.120,
          "NORMAL/LOW share is not close to 8:1; observed " +
              std::to_string(share));
}

void test_max_preemption() {
    SchedulerConfig config = base_config(1);
    config.reduction_budget = 256;
    Scheduler scheduler(config);

    std::atomic<bool> stop{false};
    std::atomic<bool> in_callback{false};
    std::atomic<bool> max_preempted{false};
    std::atomic<std::uint64_t> normal_reductions{0};

    const ActorId normal_id = scheduler.spawn_on(
        0, ActorOptions{}, [&](ActorContext &context) {
            if (stop.load(std::memory_order_acquire)) {
                context.finish();
                return;
            }
            in_callback.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::microseconds(500));
            while (context.consume(1)) {
                normal_reductions.fetch_add(1, std::memory_order_relaxed);
            }
            in_callback.store(false, std::memory_order_release);
            if (context.preempted_by_max()) {
                max_preempted.store(true, std::memory_order_release);
            }
        });
    check(normal_id != kInvalidActor, "normal actor was not spawned");

    check(wait_until(
              [&in_callback]() {
                  return in_callback.load(std::memory_order_acquire);
              },
              std::chrono::milliseconds(1000)),
          "normal actor never entered a reducible callback");

    ActorOptions max_options;
    max_options.priority = Priority::MAX;
    const ActorId max_id = scheduler.spawn_on(
        0, max_options, [](ActorContext &context) {
            while (context.consume(1)) {
            }
            context.finish();
        });
    check(max_id != kInvalidActor, "MAX actor was not spawned");

    check(wait_until(
              [&scheduler, max_id]() {
                  const auto stats = scheduler.process_stats(max_id);
                  return stats.has_value() &&
                         stats->state == ProcessState::EXITED;
              },
              std::chrono::milliseconds(2000)),
          "MAX actor was not scheduled promptly");
    check(max_preempted.load(std::memory_order_acquire),
          "running NORMAL actor did not observe MAX preemption");

    stop.store(true, std::memory_order_release);
    check(scheduler.wait_for_completion(std::chrono::milliseconds(5000)),
          "normal actor did not finish after stop");
}

void test_suspend_and_precise_wake() {
    constexpr int message_count = 100;

    SchedulerConfig config = base_config(1);
    config.reduction_budget = 128;
    Scheduler scheduler(config);

    std::atomic<int> processed{0};
    ActorOptions options;
    options.priority = Priority::HIGH;
    const ActorId responder = scheduler.spawn_on(
        0, options, [&processed](ActorContext &context) {
            if (processed.load(std::memory_order_acquire) >= message_count) {
                context.finish();
                return;
            }
            Message message;
            if (!context.try_receive(message)) {
                context.suspend();
                return;
            }
            processed.fetch_add(1, std::memory_order_acq_rel);
            if (processed.load(std::memory_order_acquire) >= message_count) {
                context.finish();
            }
        });
    check(responder != kInvalidActor, "responder was not spawned");

    check(wait_until(
              [&scheduler]() {
                  return scheduler.waiting_actors() == 1;
              },
              std::chrono::milliseconds(2000)),
          "responder did not enter WAITING");

    for (int i = 0; i < message_count; ++i) {
        check(scheduler.send(
                  responder,
                  std::make_shared<int>(i)),
              "message send failed");
    }

    check(scheduler.wait_for_completion(std::chrono::milliseconds(5000)),
          "responder did not consume every message");
    check(processed.load(std::memory_order_acquire) == message_count,
          "not every message was processed");

    const auto stats = scheduler.process_stats(responder);
    check(stats.has_value(), "missing responder statistics");
    check(stats->state == ProcessState::EXITED, "responder did not exit");
    check(stats->messages_received ==
              static_cast<std::uint64_t>(message_count),
          "mailbox receive count is wrong");
    check(stats->wait_count >= 1, "no wait latency was recorded");
    check(stats->wait_max_nanoseconds > 0,
          "wait maximum latency was not positive");
}

void update_max(std::atomic<std::uint64_t> &value, std::uint64_t candidate) {
    std::uint64_t observed = value.load(std::memory_order_acquire);
    while (candidate > observed &&
           !value.compare_exchange_weak(observed, candidate,
                                        std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
    }
}

void test_mixed_compute_and_messages() {
    constexpr int cpu_actor_count = 6;
    constexpr int responder_count = 4;
    constexpr int message_count = 20000;

    SchedulerConfig config;
    config.worker_count = 4;
    config.reduction_budget = 4000;
    config.migration_interval = std::chrono::microseconds(500);
    config.steal_cooldown_slices = 2;
    Scheduler scheduler(config);

    std::atomic<bool> stop_cpu{false};
    std::atomic<bool> stop_responders{false};
    std::atomic<int> processed{0};
    std::atomic<std::uint64_t> maximum_latency{0};
    std::vector<ActorId> cpu_ids;

    for (int i = 0; i < cpu_actor_count; ++i) {
        ActorOptions options;
        options.priority = Priority::NORMAL;
        cpu_ids.push_back(scheduler.spawn_on(
            0, options, [&stop_cpu](ActorContext &context) {
                if (stop_cpu.load(std::memory_order_acquire)) {
                    context.finish();
                    return;
                }
                std::uint64_t accumulator = 1;
                while (context.consume(1)) {
                    accumulator = accumulator * 1664525U + 1013904223U;
                }
                if (accumulator == 0) {
                    context.send(context.id(), Message{});
                }
            }));
    }

    std::vector<ActorId> responders;
    responders.reserve(responder_count);
    for (int i = 0; i < responder_count; ++i) {
        ActorOptions options;
        options.priority = Priority::HIGH;
        responders.push_back(scheduler.spawn_on(
            static_cast<CoreId>(i),
            options,
            [&processed, &maximum_latency,
             &stop_responders](ActorContext &context) {
                if (stop_responders.load(std::memory_order_acquire)) {
                    context.finish();
                    return;
                }
                Message message;
                if (!context.try_receive(message)) {
                    context.suspend();
                    return;
                }
                if (stop_responders.load(std::memory_order_acquire)) {
                    context.finish();
                    return;
                }
                const auto stamp =
                    std::static_pointer_cast<std::uint64_t>(message);
                const std::uint64_t now = wall_nanoseconds();
                if (stamp && now > *stamp) {
                    update_max(maximum_latency, now - *stamp);
                }
                std::uint64_t sink = *stamp;
                for (int step = 0; step < 8; ++step) {
                    sink = sink * 6364136223846793005ULL + 1U;
                    (void)context.consume(1);
                }
                const int total =
                    processed.fetch_add(1, std::memory_order_acq_rel) + 1;
                if (total >= message_count) {
                    context.finish();
                }
            }));
    }

    for (int i = 0; i < message_count; ++i) {
        const auto stamp =
            std::make_shared<std::uint64_t>(wall_nanoseconds());
        const ActorId target =
            responders[static_cast<std::size_t>(i) % responders.size()];
        check(scheduler.send(target, stamp), "mixed-workload send failed");
    }

    const bool drained = wait_until(
              [&processed]() {
                  return processed.load(std::memory_order_acquire) >=
                         message_count;
              },
              std::chrono::milliseconds(5000));
    if (!drained) {
        const SchedulerStats diagnostic = scheduler.stats();
        std::cerr << "mixed diagnostic: processed="
                  << processed.load(std::memory_order_acquire)
                  << " live=" << diagnostic.live
                  << " runnable=" << diagnostic.runnable
                  << " running=" << diagnostic.running
                  << " waiting=" << diagnostic.waiting
                  << " steals=" << diagnostic.steal_successes << '\n';
        for (const CoreStats &core : diagnostic.cores) {
            std::cerr << "  core " << core.id << " q=" << core.runnable
                      << " r=" << core.running
                      << " slices=" << core.slices << '\n';
        }
        for (ActorId id : cpu_ids) {
            const auto stats = scheduler.process_stats(id);
            if (stats) {
                std::cerr << "  cpu " << id << " state="
                          << to_string(stats->state)
                          << " core=" << stats->last_core
                          << " slices=" << stats->slices << '\n';
            }
        }
        for (ActorId id : responders) {
            const auto stats = scheduler.process_stats(id);
            if (stats) {
                std::cerr << "  msg " << id << " state="
                          << to_string(stats->state)
                          << " core=" << stats->last_core
                          << " slices=" << stats->slices
                          << " recv=" << stats->messages_received << '\n';
            }
        }
    }
    check(drained, "message responders were starved by CPU actors");
    stop_responders.store(true, std::memory_order_release);
    for (ActorId responder : responders) {
        (void)scheduler.send(responder, Message{});
    }
    stop_cpu.store(true, std::memory_order_release);
    const bool mixed_drained =
        scheduler.wait_for_completion(std::chrono::milliseconds(5000));
    if (!mixed_drained) {
        const SchedulerStats diagnostic = scheduler.stats();
        std::cerr << "mixed drain diagnostic: processed="
                  << processed.load(std::memory_order_acquire)
                  << " live=" << diagnostic.live
                  << " runnable=" << diagnostic.runnable
                  << " running=" << diagnostic.running
                  << " waiting=" << diagnostic.waiting << '\n';
        for (ActorId id : cpu_ids) {
            const auto stats = scheduler.process_stats(id);
            if (stats) {
                std::cerr << "  cpu " << id << " state="
                          << to_string(stats->state)
                          << " core=" << stats->last_core
                          << " slices=" << stats->slices << '\n';
            }
        }
        for (ActorId id : responders) {
            const auto stats = scheduler.process_stats(id);
            if (stats) {
                std::cerr << "  msg " << id << " state="
                          << to_string(stats->state)
                          << " core=" << stats->last_core
                          << " slices=" << stats->slices
                          << " recv=" << stats->messages_received << '\n';
            }
        }
    }
    check(mixed_drained, "mixed workload did not drain");
    check(processed.load(std::memory_order_acquire) == message_count,
          "mixed workload lost messages");

    const std::uint64_t max_latency =
        maximum_latency.load(std::memory_order_acquire);
    std::cout << "  mixed max message latency: "
              << (static_cast<double>(max_latency) / 1000000.0) << " ms\n";
    check(max_latency < 500ULL * 1000ULL * 1000ULL,
          "message latency exceeded the soft-real-time bound");

    std::uint64_t cpu_reductions = 0;
    std::uint64_t cpu_slices = 0;
    for (ActorId id : cpu_ids) {
        const auto stats = scheduler.process_stats(id);
        check(stats.has_value(), "missing CPU process statistics");
        cpu_reductions += stats->reductions;
        cpu_slices += stats->slices;
        check(stats->slices > 0, "a CPU actor never ran");
    }
    check(cpu_reductions > 1000000,
          "CPU actors did not perform enough long-running work");
    check(cpu_slices > 100, "CPU actors were not repeatedly preempted");

    const SchedulerStats final_stats = scheduler.stats();
    check(final_stats.exited ==
              static_cast<std::uint64_t>(cpu_actor_count +
                                         responder_count),
          "mixed workload did not exit every actor");
    check(final_stats.live == 0, "mixed workload left live actors");
}

void test_burst_steal_balance() {
    constexpr int burst_count = 10000;
    constexpr int pinned_count = 40;
    constexpr int affine_count = 8;
    constexpr int slices_per_actor = 4;

    SchedulerConfig config;
    config.worker_count = 4;
    config.reduction_budget = 128;
    config.steal_cooldown_slices = 2;
    config.migration_interval = std::chrono::microseconds(500);
    Scheduler scheduler(config);

    std::atomic<int> completed{0};
    std::vector<ActorId> pinned_ids;
    std::vector<ActorId> affine_ids;
    pinned_ids.reserve(pinned_count);
    affine_ids.reserve(affine_count);

    const auto make_body = [&completed]() {
        auto remaining = std::make_shared<int>(slices_per_actor - 1);
        return [remaining, &completed](ActorContext &context) {
            if (*remaining <= 0) {
                completed.fetch_add(1, std::memory_order_acq_rel);
                context.finish();
                return;
            }
            --*remaining;
            while (context.consume(1)) {
            }
        };
    };

    const auto started = Clock::now();
    for (int i = 0; i < burst_count; ++i) {
        ActorOptions options;
        options.priority = Priority::NORMAL;
        if (i < pinned_count) {
            options.non_migratable = true;
            pinned_ids.push_back(scheduler.spawn_on(0, options,
                                                    make_body()));
        } else {
            check(scheduler.spawn_on(0, options, make_body()) !=
                      kInvalidActor,
                  "burst actor was not spawned");
        }
    }
    for (int i = 0; i < affine_count; ++i) {
        ActorOptions options;
        options.affinity = static_cast<CoreId>(2);
        affine_ids.push_back(scheduler.spawn_on(2, options, make_body()));
    }

    check(wait_until(
              [&completed, burst_count, affine_count]() {
                  return completed.load(std::memory_order_acquire) >=
                         burst_count + affine_count;
              },
              std::chrono::milliseconds(5000)),
          "burst actors did not drain through work stealing");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - started);
    check(elapsed < std::chrono::milliseconds(2500),
          "burst balancing took too long");
    check(scheduler.wait_for_completion(std::chrono::milliseconds(2000)),
          "burst completion was not observable");

    check(completed.load(std::memory_order_acquire) ==
              burst_count + affine_count,
          "burst lost actors");
    const SchedulerStats stats = scheduler.stats();
    check(stats.spawned ==
              static_cast<std::uint64_t>(burst_count + affine_count),
          "spawn count mismatch");
    check(stats.exited == stats.spawned, "exit count mismatch");
    check(stats.live == 0 && stats.runnable == 0 && stats.running == 0,
          "burst left runnable or live processes");
    check(stats.steal_successes > 0, "work stealing never succeeded");
    check(stats.steal_attempts >= stats.steal_successes,
          "steal attempt accounting is inconsistent");

    std::size_t busy_cores = 0;
    for (const CoreStats &core : stats.cores) {
        if (core.slices != 0) {
            ++busy_cores;
        }
    }
    check(busy_cores >= 2, "burst was not distributed across cores");

    for (ActorId id : pinned_ids) {
        const auto process = scheduler.process_stats(id);
        check(process.has_value(), "missing pinned statistics");
        check(process->last_core == 0,
              "non-migratable actor changed cores");
        check(process->steals == 0 && process->migrations == 0,
              "non-migratable actor was moved");
    }
    for (ActorId id : affine_ids) {
        const auto process = scheduler.process_stats(id);
        check(process.has_value(), "missing affinity statistics");
        check(process->last_core == 2,
              "hard-affinity actor changed cores");
        check(process->steals == 0 && process->migrations == 0,
              "hard-affinity actor was moved");
    }
}

void test_equal_priority_message_fairness() {
    constexpr int message_count = 2000;

    SchedulerConfig config = base_config(1);
    config.reduction_budget = 512;
    Scheduler scheduler(config);

    std::atomic<bool> stop_cpu{false};
    std::atomic<int> processed{0};
    std::atomic<std::uint64_t> maximum_latency{0};

    check(scheduler.spawn_on(
              0, ActorOptions{}, [&stop_cpu](ActorContext &context) {
                  if (stop_cpu.load(std::memory_order_acquire)) {
                      context.finish();
                      return;
                  }
                  while (context.consume(1)) {
                  }
              }) != kInvalidActor,
          "fairness CPU actor was not spawned");

    const ActorId responder = scheduler.spawn_on(
        0, ActorOptions{},
        [&processed, &maximum_latency](ActorContext &context) {
            if (processed.load(std::memory_order_acquire) >= message_count) {
                context.finish();
                return;
            }
            Message message;
            if (!context.try_receive(message)) {
                context.suspend();
                return;
            }
            const auto stamp =
                std::static_pointer_cast<std::uint64_t>(message);
            const std::uint64_t now = wall_nanoseconds();
            if (stamp && now > *stamp) {
                update_max(maximum_latency, now - *stamp);
            }
            const int total =
                processed.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (total >= message_count) {
                context.finish();
            }
        });
    check(responder != kInvalidActor,
          "fairness responder was not spawned");

    for (int i = 0; i < message_count; ++i) {
        check(scheduler.send(
                  responder,
                  std::make_shared<std::uint64_t>(wall_nanoseconds())),
              "fairness message send failed");
    }
    check(wait_until(
              [&processed]() {
                  return processed.load(std::memory_order_acquire) >=
                         message_count;
              },
              std::chrono::milliseconds(5000)),
          "same-priority NORMAL responder was starved by a NORMAL CPU actor");

    stop_cpu.store(true, std::memory_order_release);
    check(scheduler.wait_for_completion(std::chrono::milliseconds(5000)),
          "equal-priority workload did not drain");
    check(processed.load(std::memory_order_acquire) == message_count,
          "equal-priority workload lost messages");
    std::cout << "  equal-priority max message latency: "
              << (static_cast<double>(
                      maximum_latency.load(std::memory_order_acquire)) /
                  1000000.0)
              << " ms\n";
    check(maximum_latency.load(std::memory_order_acquire) <
              500ULL * 1000ULL * 1000ULL,
          "equal-priority message latency exceeded the bound");
}

void test_explicit_migration() {
    constexpr int count = 2000;
    constexpr int actor_slices = 8;

    SchedulerConfig config = base_config(2);
    config.enable_work_stealing = false;
    config.enable_migration_balancing = false;
    config.reduction_budget = 128;
    Scheduler scheduler(config);

    std::atomic<int> completed{0};
    const auto make_body = [&completed]() {
        auto remaining = std::make_shared<int>(actor_slices - 1);
        return [remaining, &completed](ActorContext &context) {
            if (*remaining <= 0) {
                completed.fetch_add(1, std::memory_order_acq_rel);
                context.finish();
                return;
            }
            --*remaining;
            while (context.consume(1)) {
            }
        };
    };

    for (int i = 0; i < count; ++i) {
        check(scheduler.spawn_on(0, ActorOptions{}, make_body()) !=
                  kInvalidActor,
              "migration actor was not spawned");
    }

    const auto deadline = Clock::now() + std::chrono::milliseconds(500);
    bool migrated = false;
    while (Clock::now() < deadline && !migrated) {
        migrated = scheduler.balance_once();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(migrated, "explicit migration balancing did not move an actor");
    check(scheduler.wait_for_completion(std::chrono::milliseconds(5000)),
          "migration workload did not finish");
    check(completed.load(std::memory_order_acquire) == count,
          "migration workload lost actors");

    const SchedulerStats stats = scheduler.stats();
    check(stats.migrations >= 1, "migration counter was not incremented");
    check(stats.cores.size() == 2, "unexpected core count");
    check(stats.cores[0].slices > 0 && stats.cores[1].slices > 0,
          "both cores did not execute after migration");
}

void run_test(const std::string &name, void (*test)()) {
    std::cout << "[ RUN      ] " << name << '\n';
    test();
    std::cout << "[       OK ] " << name << '\n';
}

} // namespace

int main() {
    try {
        run_test("weighted NORMAL/LOW 8:1", test_weighted_normal_low);
        run_test("MAX strict preemption", test_max_preemption);
        run_test("suspend and precise wake", test_suspend_and_precise_wake);
        run_test("mixed CPU and message load", test_mixed_compute_and_messages);
        run_test("equal-priority message fairness",
                 test_equal_priority_message_fairness);
        run_test("10k burst stealing", test_burst_steal_balance);
        run_test("explicit migration balancing", test_explicit_migration);
    } catch (const TestFailure &failure) {
        std::cerr << "[  FAILED  ] " << failure.what() << '\n';
        return 1;
    } catch (const std::exception &failure) {
        std::cerr << "[  FAILED  ] unexpected exception: "
                  << failure.what() << '\n';
        return 1;
    }

    std::cout << "[  PASSED  ] all scheduler tests\n";
    return 0;
}
