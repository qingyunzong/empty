#include "eevdf/eevdf.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <vector>

using namespace eevdf;

namespace {

int g_failures = 0;

#define CHECK(condition)                                                                    \
    do {                                                                                    \
        if (!(condition)) {                                                                 \
            std::cerr << "CHECK failed: " << #condition << " at " << __FILE__ << ':'          \
                      << __LINE__ << '\n';                                                  \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (false)

DurationNs percentile(std::vector<DurationNs> values, double fraction) {
    std::sort(values.begin(), values.end());
    std::size_t index = static_cast<std::size_t>(
        fraction * static_cast<double>(values.size() - 1));
    return values[index];
}

void test_augmented_rb_prefix_query() {
    EevdfTree tree;
    std::mt19937_64 rng(0x123456789ABCDEF0ULL);
    std::map<TreeKey, VirtualTicks> reference;

    constexpr int insert_count = 3000;
    for (int i = 1; i <= insert_count; ++i) {
        VirtualTicks vruntime = static_cast<VirtualTicks>(rng() % 800U);
        TaskId id = static_cast<TaskId>(i);
        TreeKey key{vruntime, id};
        VirtualTicks deadline = vruntime + static_cast<VirtualTicks>(1 + rng() % 200U);
        CHECK(tree.insert(key, deadline));
        reference.emplace(key, deadline);
        if (i % 101 == 0) {
            CHECK(tree.validate());
        }
    }
    CHECK(tree.validate());

    for (int limit = -50; limit <= 850; limit += 17) {
        Candidate actual = tree.earliest_eligible(static_cast<VirtualTicks>(limit));
        Candidate expected{};
        for (const auto& entry : reference) {
            const TreeKey& key = entry.first;
            if (key.vruntime <= static_cast<VirtualTicks>(limit)) {
                expected = best_candidate(
                    expected, Candidate{entry.second, key.id, true});
            }
        }
        CHECK(actual.valid == expected.valid);
        if (expected.valid) {
            CHECK(actual.deadline == expected.deadline);
            CHECK(actual.task_id == expected.task_id);
        }
    }

    std::vector<TreeKey> keys;
    keys.reserve(reference.size());
    for (const auto& entry : reference) {
        keys.push_back(entry.first);
    }
    std::shuffle(keys.begin(), keys.end(), rng);

    for (std::size_t i = 0; i < keys.size() / 2; ++i) {
        CHECK(tree.erase(keys[i]));
        reference.erase(keys[i]);
        if (i % 97 == 0) {
            CHECK(tree.validate());
        }
    }
    CHECK(tree.size() == reference.size());
    CHECK(tree.validate());

    for (int limit = 0; limit <= 800; limit += 31) {
        Candidate actual = tree.earliest_eligible(static_cast<VirtualTicks>(limit));
        Candidate expected{};
        for (const auto& entry : reference) {
            if (entry.first.vruntime <= static_cast<VirtualTicks>(limit)) {
                expected = best_candidate(
                    expected, Candidate{entry.second, entry.first.id, true});
            }
        }
        CHECK(actual.valid == expected.valid);
        if (expected.valid) {
            CHECK(actual.deadline == expected.deadline);
            CHECK(actual.task_id == expected.task_id);
        }
    }

    std::vector<TreeKey> remaining;
    remaining.reserve(reference.size());
    for (const auto& entry : reference) {
        remaining.push_back(entry.first);
    }
    for (const TreeKey& key : remaining) {
        CHECK(tree.erase(key));
    }
    CHECK(tree.size() == 0U);
    CHECK(tree.validate());
}

void test_deadline_selection_and_slice_requeue() {
    SchedulerConfig config;
    config.default_slice_ns = 1'000'000;
    Scheduler scheduler(config);

    TaskSpec first_spec;
    first_spec.weight = 1;
    first_spec.slice_ns = 1'000'000;
    TaskId first = scheduler.add_task(first_spec);

    TaskSpec second_spec;
    second_spec.weight = 2;
    second_spec.slice_ns = 1'000'000;
    TaskId second = scheduler.add_task(second_spec);

    TaskSpec third_spec;
    third_spec.weight = 3;
    third_spec.slice_ns = 1'000'000;
    TaskId third = scheduler.add_task(third_spec);

    CHECK(scheduler.select() == std::optional<TaskId>(third));
    CHECK(scheduler.snapshot(third).deadline < scheduler.snapshot(second).deadline);
    CHECK(scheduler.snapshot(second).deadline < scheduler.snapshot(first).deadline);

    scheduler.run_for(third, 1'000'000);
    scheduler.validate();
    TaskSnapshot third_after = scheduler.snapshot(third);
    CHECK(third_after.slices_completed == 1U);
    CHECK(third_after.vruntime > scheduler.virtual_time());

    std::optional<TaskId> next = scheduler.select();
    CHECK(next.has_value());
    CHECK(*next == second);

    scheduler.run_for(second, 1'000'000);
    scheduler.validate();
    CHECK(scheduler.snapshot(second).slices_completed == 1U);
}

void test_weight_fairness_convergence() {
    Scheduler scheduler;
    const std::array<Weight, 3> weights{1, 2, 3};
    std::vector<TaskId> ids;
    ids.reserve(weights.size());

    for (Weight weight : weights) {
        TaskSpec spec;
        spec.weight = weight;
        spec.slice_ns = 4'000'000;
        ids.push_back(scheduler.add_task(spec));
    }

    constexpr DurationNs tick_ns = 1'000'000;
    constexpr int ticks = 80'000;
    for (int step = 0; step < ticks; ++step) {
        std::optional<TaskId> selected = scheduler.select();
        CHECK(selected.has_value());
        if (selected.has_value()) {
            scheduler.run_for(*selected, tick_ns);
        }
        if (step % 2'000 == 0) {
            scheduler.validate();
        }
    }
    scheduler.validate();

    std::vector<DurationNs> cpu;
    cpu.reserve(ids.size());
    DurationNs total_cpu = 0;
    for (TaskId id : ids) {
        DurationNs value = scheduler.snapshot(id).cpu_ns;
        cpu.push_back(value);
        total_cpu += value;
    }

    std::cout << "[fairness] cpu_ns=" << cpu[0] << ',' << cpu[1] << ',' << cpu[2]
              << " shares=" << static_cast<double>(cpu[0]) / static_cast<double>(total_cpu)
              << ',' << static_cast<double>(cpu[1]) / static_cast<double>(total_cpu)
              << ',' << static_cast<double>(cpu[2]) / static_cast<double>(total_cpu) << '\n';

    for (std::size_t i = 0; i < weights.size(); ++i) {
        double observed = static_cast<double>(cpu[i]) / static_cast<double>(total_cpu);
        double expected = static_cast<double>(weights[i]) / 6.0;
        CHECK(std::fabs(observed - expected) < 0.002);
    }
    CHECK(std::fabs(static_cast<double>(cpu[1]) / static_cast<double>(cpu[0]) - 2.0) < 0.02);
    CHECK(std::fabs(static_cast<double>(cpu[2]) / static_cast<double>(cpu[0]) - 3.0) < 0.03);
}

struct LatencyJob {
    int group;
    DurationNs arrival_ns;
    DurationNs work_ns;
    DurationNs slice_ns;
    Weight weight;
};

struct LatencyResult {
    int group;
    DurationNs arrival_ns;
    DurationNs start_ns;
    DurationNs finish_ns;
};

std::vector<LatencyResult> run_latency_scenario() {
    SchedulerConfig config;
    config.min_slice_ns = 50'000;
    Scheduler scheduler(config);

    std::vector<LatencyJob> jobs;
    jobs.reserve(68);
    for (int i = 0; i < 64; ++i) {
        jobs.push_back(LatencyJob{
            0,
            static_cast<DurationNs>(i) * 1'000'000,
            500'000,
            500'000,
            1});
    }
    for (int i = 0; i < 4; ++i) {
        jobs.push_back(LatencyJob{1, 0, 100'000'000, 20'000'000, 1});
    }

    struct Runtime {
        DurationNs remaining_ns;
        DurationNs start_ns;
        bool started;
    };

    std::vector<bool> added(jobs.size(), false);
    std::map<TaskId, std::size_t> job_index;
    std::map<TaskId, Runtime> runtime;
    std::vector<LatencyResult> results;
    results.reserve(jobs.size());

    constexpr DurationNs tick_ns = 100'000;
    DurationNs now_ns = 0;
    int guard = 0;

    while (results.size() < jobs.size() && guard++ < 2'000'000) {
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            if (!added[i] && jobs[i].arrival_ns <= now_ns) {
                TaskSpec spec;
                spec.weight = jobs[i].weight;
                spec.slice_ns = jobs[i].slice_ns;
                TaskId id = scheduler.add_task(spec);
                added[i] = true;
                job_index[id] = i;
                runtime.emplace(id, Runtime{jobs[i].work_ns, 0, false});
            }
        }

        std::optional<TaskId> selected = scheduler.select();
        if (!selected.has_value()) {
            now_ns += tick_ns;
            continue;
        }

        TaskId id = *selected;
        Runtime& current = runtime.at(id);
        if (!current.started) {
            current.started = true;
            current.start_ns = now_ns;
        }

        DurationNs run_ns = std::min(tick_ns, current.remaining_ns);
        scheduler.run_for(id, run_ns);
        current.remaining_ns -= run_ns;
        now_ns += run_ns;

        if (current.remaining_ns == 0) {
            std::size_t index = job_index.at(id);
            results.push_back(LatencyResult{
                jobs[index].group,
                jobs[index].arrival_ns,
                current.start_ns,
                now_ns});
            scheduler.remove_task(id);
            runtime.erase(id);
            job_index.erase(id);
        }

        if (guard % 10'000 == 0) {
            scheduler.validate();
        }
    }

    scheduler.validate();
    CHECK(results.size() == jobs.size());
    return results;
}

void test_short_slice_tail_latency() {
    std::vector<LatencyResult> results = run_latency_scenario();
    std::vector<DurationNs> interactive_response;
    std::vector<DurationNs> interactive_start;
    std::vector<DurationNs> batch_response;

    for (const LatencyResult& result : results) {
        DurationNs response = result.finish_ns - result.arrival_ns;
        if (result.group == 0) {
            interactive_response.push_back(response);
            interactive_start.push_back(result.start_ns - result.arrival_ns);
        } else {
            batch_response.push_back(response);
        }
    }

    DurationNs interactive_p99 = percentile(interactive_response, 0.99);
    DurationNs interactive_max = *std::max_element(
        interactive_response.begin(), interactive_response.end());
    DurationNs interactive_start_p99 = percentile(interactive_start, 0.99);
    DurationNs batch_p99 = percentile(batch_response, 0.99);
    DurationNs batch_max = *std::max_element(
        batch_response.begin(), batch_response.end());

    std::cout << "[latency] interactive p99/max/start-p99=" << interactive_p99
              << '/' << interactive_max << '/' << interactive_start_p99
              << " ns; batch p99/max=" << batch_p99 << '/' << batch_max << " ns\n";

    CHECK(interactive_p99 < 5'000'000);
    CHECK(interactive_max < 10'000'000);
    CHECK(interactive_start_p99 < 2'000'000);
    CHECK(batch_p99 > 100'000'000);
    CHECK(batch_max > 200'000'000);
    CHECK(batch_p99 > interactive_p99 * DurationNs{20});
}

void test_frequent_sleep_wake_lag_conservation() {
    Scheduler scheduler;
    std::vector<TaskId> background;
    for (Weight weight : {Weight{1}, Weight{2}, Weight{3}}) {
        TaskSpec spec;
        spec.weight = weight;
        spec.slice_ns = 4'000'000;
        background.push_back(scheduler.add_task(spec));
    }

    TaskSpec sleeper_spec;
    sleeper_spec.weight = 1;
    sleeper_spec.slice_ns = 250'000;
    TaskId sleeper = scheduler.add_task(sleeper_spec);

    constexpr DurationNs tick_ns = 100'000;
    constexpr int steps = 20'000;
    DurationNs now_ns = 0;
    DurationNs wake_at_ns = 0;
    bool sleeping = false;
    int sleep_cycles = 0;
    VirtualTicks maximum_sleeper_lag = 0;

    for (int step = 0; step < steps; ++step) {
        now_ns += tick_ns;

        if (!sleeping && step % 20 == 5) {
            scheduler.block_task(sleeper);
            sleeping = true;
            wake_at_ns = now_ns + 3 * tick_ns;
            ++sleep_cycles;

            TaskSnapshot blocked = scheduler.snapshot(sleeper);
            CHECK(-blocked.lag_limit <= blocked.saved_lag);
            CHECK(blocked.saved_lag <= blocked.lag_limit);
            scheduler.validate();
        }

        if (sleeping && now_ns >= wake_at_ns) {
            scheduler.wake_task(sleeper);
            sleeping = false;
            scheduler.validate();
        }

        std::optional<TaskId> selected = scheduler.select();
        CHECK(selected.has_value());
        if (selected.has_value()) {
            scheduler.run_for(*selected, tick_ns);
        }

        TaskSnapshot sleeper_snapshot = scheduler.snapshot(sleeper);
        if (!sleeper_snapshot.sleeping && sleeper_snapshot.lag > maximum_sleeper_lag) {
            maximum_sleeper_lag = sleeper_snapshot.lag;
        }

        if (step % 25 == 0) {
            scheduler.validate();
            WideInt sum_vruntime = scheduler.weighted_vruntime_sum();
            WideInt total_weight = scheduler.total_weight();
            WideInt rational_lag_numerator = 0;

            for (const TaskSnapshot& snapshot : scheduler.snapshots()) {
                if (snapshot.sleeping) {
                    continue;
                }
                rational_lag_numerator +=
                    static_cast<WideInt>(snapshot.weight) *
                    (sum_vruntime -
                     total_weight * static_cast<WideInt>(snapshot.vruntime));
            }

            WideInt rounded_lag_sum = scheduler.rounded_weighted_lag_sum();
            CHECK(rational_lag_numerator == 0);
            CHECK(rounded_lag_sum <= 0);
            CHECK(rounded_lag_sum > -total_weight);
        }
    }

    if (sleeping) {
        scheduler.wake_task(sleeper);
    }
    scheduler.validate();

    TaskSnapshot final_sleeper = scheduler.snapshot(sleeper);
    std::cout << "[sleep] cycles=" << sleep_cycles
              << " wake_count=" << final_sleeper.wake_count
              << " max_sleeper_lag=" << maximum_sleeper_lag
              << " limit=" << final_sleeper.lag_limit << '\n';

    CHECK(sleep_cycles > 500);
    CHECK(final_sleeper.wake_count == static_cast<std::uint64_t>(sleep_cycles));
    CHECK(maximum_sleeper_lag <= final_sleeper.lag_limit + VirtualTicks{10'000});
    for (TaskId id : background) {
        CHECK(scheduler.snapshot(id).cpu_ns > 0);
    }
}

void test_dynamic_weight_and_slice() {
    Scheduler scheduler;

    TaskSpec long_slice_spec;
    long_slice_spec.weight = 1;
    long_slice_spec.slice_ns = 10'000'000;
    TaskId long_slice = scheduler.add_task(long_slice_spec);

    TaskSpec short_slice_spec;
    short_slice_spec.weight = 1;
    short_slice_spec.slice_ns = 1'000'000;
    TaskId short_slice = scheduler.add_task(short_slice_spec);

    CHECK(scheduler.select() == std::optional<TaskId>(short_slice));
    scheduler.set_slice(long_slice, 200'000);
    CHECK(scheduler.snapshot(long_slice).deadline <
          scheduler.snapshot(short_slice).deadline);
    CHECK(scheduler.select() == std::optional<TaskId>(long_slice));

    scheduler.set_weight(short_slice, 10);
    CHECK(scheduler.snapshot(short_slice).deadline <
          scheduler.snapshot(long_slice).deadline);
    CHECK(scheduler.select() == std::optional<TaskId>(short_slice));

    scheduler.set_nice(long_slice, 19);
    CHECK(scheduler.snapshot(long_slice).weight == Scheduler::weight_for_nice(19));
    CHECK(scheduler.snapshot(long_slice).deadline <
          scheduler.snapshot(short_slice).deadline);
    CHECK(scheduler.select() == std::optional<TaskId>(long_slice));
    scheduler.validate();

    Scheduler fair;
    TaskSpec equal_spec;
    equal_spec.weight = 1;
    equal_spec.slice_ns = 1'000'000;
    TaskId first = fair.add_task(equal_spec);
    TaskId second = fair.add_task(equal_spec);

    constexpr DurationNs tick_ns = 1'000'000;
    for (int step = 0; step < 10'000; ++step) {
        TaskId selected = *fair.select();
        fair.run_for(selected, tick_ns);
    }
    DurationNs first_before = fair.snapshot(first).cpu_ns;
    DurationNs second_before = fair.snapshot(second).cpu_ns;

    fair.set_weight(first, 3);
    for (int step = 0; step < 30'000; ++step) {
        TaskId selected = *fair.select();
        fair.run_for(selected, tick_ns);
        if (step % 5'000 == 0) {
            fair.validate();
        }
    }
    fair.validate();

    DurationNs first_delta = fair.snapshot(first).cpu_ns - first_before;
    DurationNs second_delta = fair.snapshot(second).cpu_ns - second_before;
    double ratio = static_cast<double>(first_delta) / static_cast<double>(second_delta);
    std::cout << "[reweight] phase CPU delta=" << first_delta << ',' << second_delta
              << " ratio=" << ratio << '\n';
    CHECK(ratio > 2.5);
    CHECK(ratio < 3.5);
}

void test_relative_fixed_point_rebase() {
    SchedulerConfig config;
    config.rebase_high_water = 20'000'000'000LL;
    config.rebase_step = 10'000'000'000LL;
    Scheduler scheduler(config);

    TaskSpec spec;
    spec.weight = 1;
    spec.slice_ns = 1'000'000;
    TaskId first = scheduler.add_task(spec);
    TaskId second = scheduler.add_task(spec);
    TaskId long_sleeper = scheduler.add_task(spec);
    scheduler.block_task(long_sleeper);

    constexpr DurationNs tick_ns = 1'000;
    for (int step = 0; step < 50'000; ++step) {
        std::optional<TaskId> selected = scheduler.select();
        CHECK(selected.has_value());
        if (selected.has_value()) {
            scheduler.run_for(*selected, tick_ns);
        }
        if (step % 1'000 == 0) {
            scheduler.validate();
        }
    }
    scheduler.maintain_virtual_time();
    scheduler.validate();
    scheduler.wake_task(long_sleeper);
    scheduler.validate();

    TaskSnapshot first_snapshot = scheduler.snapshot(first);
    TaskSnapshot second_snapshot = scheduler.snapshot(second);
    TaskSnapshot sleeper_snapshot = scheduler.snapshot(long_sleeper);
    std::cout << "[rebase] V=" << scheduler.virtual_time()
              << " first.vr=" << first_snapshot.vruntime
              << " second.vr=" << second_snapshot.vruntime
              << " sleeper.vr=" << sleeper_snapshot.vruntime << '\n';
    CHECK(first_snapshot.vruntime > std::numeric_limits<VirtualTicks>::min());
    CHECK(second_snapshot.vruntime < std::numeric_limits<VirtualTicks>::max());
    CHECK(sleeper_snapshot.wake_count == 1U);
}

} // namespace

int main() {
    test_augmented_rb_prefix_query();
    test_deadline_selection_and_slice_requeue();
    test_weight_fairness_convergence();
    test_short_slice_tail_latency();
    test_frequent_sleep_wake_lag_conservation();
    test_dynamic_weight_and_slice();
    test_relative_fixed_point_rebase();

    if (g_failures == 0) {
        std::cout << "All EEVDF tests passed.\n";
        return 0;
    }
    std::cerr << g_failures << " EEVDF test check(s) failed.\n";
    return 1;
}
