#include "iosched/hierarchical_io_scheduler.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <numeric>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void Fail(const std::string& message) {
    ++failures;
    std::cerr << "FAIL: " << message << '\n';
}

void Check(bool condition, const std::string& message) {
    if (!condition) {
        Fail(message);
    }
}

void CheckClose(double actual, double expected, double relative_tolerance,
                const std::string& message) {
    const double scale = std::max(1.0e-12, std::abs(expected));
    const double error = std::abs(actual - expected) / scale;
    if (!(error <= relative_tolerance)) {
        std::ostringstream out;
        out << message << " (actual=" << actual << ", expected=" << expected
            << ", relative_error=" << error << ')';
        Fail(out.str());
    }
}

iosched::CostModel UniformCost(double cost_us = 1.0) {
    iosched::CostModel model;
    model.base_us = {cost_us, cost_us, cost_us, cost_us};
    model.per_page_us = {0.0, 0.0, 0.0, 0.0};
    return model;
}

iosched::SchedulerConfig FairConfig() {
    iosched::SchedulerConfig config;
    config.tolerance_vtime = 1.0e9;
    config.latency_min_samples = 8;
    config.latency_window = 64;
    config.rate_update_interval = 16;
    return config;
}

struct ThreeLevelTree {
    explicit ThreeLevelTree(iosched::SchedulerConfig config,
                            iosched::CostModel model)
        : scheduler(std::move(config), std::move(model)) {
        root = scheduler.Root();
        batch = scheduler.CreateGroup(root, {7000.0, {}});
        online = scheduler.CreateGroup(root, {3000.0, {}});
        batch_a = scheduler.CreateGroup(batch, {4000.0, {}});
        batch_b = scheduler.CreateGroup(batch, {6000.0, {}});
        online_a = scheduler.CreateGroup(online, {5000.0, {}});
        online_b = scheduler.CreateGroup(online, {5000.0, {}});
        leaf1 = scheduler.CreateGroup(batch_a, {2000.0, {}});
        leaf2 = scheduler.CreateGroup(batch_a, {8000.0, {}});
        leaf3 = scheduler.CreateGroup(batch_b, {10000.0, {}});
        leaf4 = scheduler.CreateGroup(online_a, {10000.0, {}});
        leaf5 = scheduler.CreateGroup(online_b, {10000.0, {}});
    }

    iosched::HierarchicalIoScheduler scheduler;
    iosched::GroupId root = iosched::kInvalidGroup;
    iosched::GroupId batch = iosched::kInvalidGroup;
    iosched::GroupId online = iosched::kInvalidGroup;
    iosched::GroupId batch_a = iosched::kInvalidGroup;
    iosched::GroupId batch_b = iosched::kInvalidGroup;
    iosched::GroupId online_a = iosched::kInvalidGroup;
    iosched::GroupId online_b = iosched::kInvalidGroup;
    iosched::GroupId leaf1 = iosched::kInvalidGroup;
    iosched::GroupId leaf2 = iosched::kInvalidGroup;
    iosched::GroupId leaf3 = iosched::kInvalidGroup;
    iosched::GroupId leaf4 = iosched::kInvalidGroup;
    iosched::GroupId leaf5 = iosched::kInvalidGroup;
};

std::vector<iosched::GroupId> FairLeaves(const ThreeLevelTree& tree) {
    return {tree.leaf1, tree.leaf2, tree.leaf3, tree.leaf4, tree.leaf5};
}

void Preload(ThreeLevelTree& tree, std::size_t count) {
    for (iosched::GroupId leaf : FairLeaves(tree)) {
        for (std::size_t i = 0; i < count; ++i) {
            tree.scheduler.Submit(leaf, iosched::IoClass::SequentialRead, 1, i);
        }
    }
}

void TestCostModel() {
    iosched::CostModel model;
    model.base_us = {10.0, 20.0, 30.0, 40.0};
    model.per_page_us = {1.0, 2.0, 3.0, 4.0};

    CheckClose(model.Estimate(iosched::IoClass::SequentialRead, 8), 18.0,
               1.0e-12, "sequential read cost");
    CheckClose(model.Estimate(iosched::IoClass::SequentialWrite, 8), 36.0,
               1.0e-12, "sequential write cost");
    CheckClose(model.Estimate(iosched::IoClass::RandomRead, 8), 54.0,
               1.0e-12, "random read cost");
    CheckClose(model.Estimate(iosched::IoClass::RandomWrite, 8), 72.0,
               1.0e-12, "random write cost");

    bool threw = false;
    try {
        model.Estimate(iosched::IoClass::SequentialRead, 0);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    Check(threw, "zero-page request must be rejected");
}

void TestHierarchicalWeightsAndRedistribution() {
    ThreeLevelTree tree(FairConfig(), UniformCost());
    for (iosched::GroupId leaf : FairLeaves(tree)) {
        tree.scheduler.Submit(leaf, iosched::IoClass::SequentialRead, 1);
    }

    const double expected_l1 = 0.7 * 0.4 * 0.2;
    const double expected_l2 = 0.7 * 0.4 * 0.8;
    const double expected_l3 = 0.7 * 0.6;
    const double expected_l4 = 0.3 * 0.5;
    const double expected_l5 = 0.3 * 0.5;
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf1), expected_l1, 1.0e-9,
               "leaf1 initial hweight");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf2), expected_l2, 1.0e-9,
               "leaf2 initial hweight");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf3), expected_l3, 1.0e-9,
               "leaf3 initial hweight");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf4), expected_l4, 1.0e-9,
               "leaf4 initial hweight");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf5), expected_l5, 1.0e-9,
               "leaf5 initial hweight");

    double active_sum = 0.0;
    for (iosched::GroupId leaf : FairLeaves(tree)) {
        active_sum += tree.scheduler.HWeightInUse(leaf);
    }
    CheckClose(active_sum, 1.0, 1.0e-9,
               "active leaf hweights must conserve 100% of the root weight");

    // leaf2 going idle gives its share back to leaf1, not to unrelated
    // branches.  The root's active sibling weights remain unchanged.
    tree.scheduler.SetActive(tree.leaf2, false);
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf1), 0.28, 1.0e-9,
               "leaf1 hweight after leaf2 idle");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf2), 0.0, 1.0e-9,
               "idle leaf2 hweight");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf3), expected_l3, 1.0e-9,
               "leaf3 hweight unaffected by batch_a sibling idle");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf4), expected_l4, 1.0e-9,
               "leaf4 hweight unaffected by batch_a sibling idle");

    active_sum = 0.0;
    for (iosched::GroupId leaf : FairLeaves(tree)) {
        active_sum += tree.scheduler.HWeightInUse(leaf);
    }
    CheckClose(active_sum, 1.0, 1.0e-9,
               "hweight sum stays conserved after idle transition");

    tree.scheduler.SetActive(tree.leaf2, true);
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf1), expected_l1, 1.0e-9,
               "leaf1 hweight restored on wake");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf2), expected_l2, 1.0e-9,
               "leaf2 hweight restored on wake");

    // Disabling an internal subtree removes its entire share from the root.
    tree.scheduler.SetActive(tree.online, false);
    CheckClose(tree.scheduler.HWeightInUse(tree.online), 0.0, 1.0e-9,
               "disabled internal group hweight");
    CheckClose(tree.scheduler.HWeightInUse(tree.batch), 1.0, 1.0e-9,
               "remaining root child receives the full root weight");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf1), 0.4 * 0.2, 1.0e-9,
               "leaf1 hweight when online subtree sleeps");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf2), 0.4 * 0.8, 1.0e-9,
               "leaf2 hweight when online subtree sleeps");
    CheckClose(tree.scheduler.HWeightInUse(tree.leaf3), 0.6, 1.0e-9,
               "leaf3 hweight when online subtree sleeps");
}

void TestWeightProportionalService() {
    ThreeLevelTree tree(FairConfig(), UniformCost());
    Preload(tree, 30000);
    const std::vector<iosched::GroupId> leaves = FairLeaves(tree);
    const std::vector<double> expected = {
        tree.scheduler.HWeightInUse(tree.leaf1),
        tree.scheduler.HWeightInUse(tree.leaf2),
        tree.scheduler.HWeightInUse(tree.leaf3),
        tree.scheduler.HWeightInUse(tree.leaf4),
        tree.scheduler.HWeightInUse(tree.leaf5),
    };

    std::vector<std::size_t> counts(leaves.size(), 0);
    const std::size_t total = 40000;
    for (std::size_t i = 0; i < total; ++i) {
        const auto dispatched = tree.scheduler.DispatchNext();
        if (!dispatched.has_value()) {
            Fail("scheduler became idle with runnable hierarchical demand");
            break;
        }
        for (std::size_t leaf = 0; leaf < leaves.size(); ++leaf) {
            if (dispatched->group == leaves[leaf]) {
                ++counts[leaf];
                break;
            }
        }
    }

    for (std::size_t i = 0; i < leaves.size(); ++i) {
        const double observed =
            static_cast<double>(counts[i]) / static_cast<double>(total);
        const std::string label = "leaf" + std::to_string(i + 1) + " share";
        CheckClose(observed, expected[i], 0.02, label);
    }
}

void TestDynamicActivationReallocatesService() {
    ThreeLevelTree tree(FairConfig(), UniformCost());
    Preload(tree, 60000);
    const std::vector<iosched::GroupId> leaves = FairLeaves(tree);

    auto run_phase = [&](std::size_t warmup, std::size_t measured) {
        std::vector<std::size_t> counts(leaves.size(), 0);
        for (std::size_t i = 0; i < warmup; ++i) {
            const auto dispatched = tree.scheduler.DispatchNext();
            if (!dispatched.has_value()) {
                Fail("scheduler idle during activation phase warmup");
                return counts;
            }
        }
        for (std::size_t i = 0; i < measured; ++i) {
            const auto dispatched = tree.scheduler.DispatchNext();
            if (!dispatched.has_value()) {
                Fail("scheduler idle during activation phase measurement");
                return counts;
            }
            for (std::size_t leaf = 0; leaf < leaves.size(); ++leaf) {
                if (dispatched->group == leaves[leaf]) {
                    ++counts[leaf];
                    break;
                }
            }
        }
        return counts;
    };

    auto counts = run_phase(3000, 8000);
    double expected_sum = 0.0;
    for (std::size_t i = 0; i < leaves.size(); ++i) {
        expected_sum += tree.scheduler.HWeightInUse(leaves[i]);
    }
    CheckClose(expected_sum, 1.0, 1.0e-9, "phase 1 hweight sum");
    for (std::size_t i = 0; i < leaves.size(); ++i) {
        const double expected = tree.scheduler.HWeightInUse(leaves[i]);
        const double observed =
            static_cast<double>(counts[i]) / 8000.0;
        CheckClose(observed, expected, 0.02,
                   "phase 1 leaf" + std::to_string(i + 1) + " share");
    }

    tree.scheduler.SetActive(tree.leaf2, false);
    counts = run_phase(1500, 8000);
    for (std::size_t i = 0; i < leaves.size(); ++i) {
        const double expected = tree.scheduler.HWeightInUse(leaves[i]);
        const double observed =
            static_cast<double>(counts[i]) / 8000.0;
        CheckClose(observed, expected, 0.02,
                   "phase 2 leaf" + std::to_string(i + 1) + " share");
    }

    tree.scheduler.SetActive(tree.leaf2, true);
    counts = run_phase(1500, 8000);
    for (std::size_t i = 0; i < leaves.size(); ++i) {
        const double expected = tree.scheduler.HWeightInUse(leaves[i]);
        const double observed =
            static_cast<double>(counts[i]) / 8000.0;
        CheckClose(observed, expected, 0.02,
                   "phase 3 leaf" + std::to_string(i + 1) + " share");
    }
}

void TestArbitraryDepthChain() {
    iosched::HierarchicalIoScheduler scheduler(FairConfig(), UniformCost());
    const auto root = scheduler.Root();
    const auto low_branch = scheduler.CreateGroup(root, {3000.0, {}});
    const auto low_l1 = scheduler.CreateGroup(low_branch, {4000.0, {}});
    const auto low_l2 = scheduler.CreateGroup(low_l1, {5000.0, {}});
    const auto low_l3 = scheduler.CreateGroup(low_l2, {6000.0, {}});
    const auto low_leaf = scheduler.CreateGroup(low_l3, {10000.0, {}});
    const auto high_branch = scheduler.CreateGroup(root, {7000.0, {}});
    const auto high_l1 = scheduler.CreateGroup(high_branch, {10000.0, {}});
    const auto high_leaf = scheduler.CreateGroup(high_l1, {10000.0, {}});

    for (std::size_t i = 0; i < 20000; ++i) {
        scheduler.Submit(low_leaf, iosched::IoClass::SequentialRead, 1, i);
        scheduler.Submit(high_leaf, iosched::IoClass::SequentialRead, 1, i);
    }
    CheckClose(scheduler.HWeightInUse(low_leaf), 0.3, 1.0e-9,
               "deep low branch hweight");
    CheckClose(scheduler.HWeightInUse(high_leaf), 0.7, 1.0e-9,
               "deep high branch hweight");

    std::size_t low_count = 0;
    std::size_t high_count = 0;
    const std::size_t measured = 12000;
    for (std::size_t i = 0; i < measured; ++i) {
        const auto io = scheduler.DispatchNext();
        Check(io.has_value(), "deep tree must stay runnable");
        if (!io.has_value()) {
            break;
        }
        if (io->group == low_leaf) {
            ++low_count;
        } else if (io->group == high_leaf) {
            ++high_count;
        }
    }
    CheckClose(static_cast<double>(low_count) / measured, 0.3, 0.02,
               "deep low branch service share");
    CheckClose(static_cast<double>(high_count) / measured, 0.7, 0.02,
               "deep high branch service share");
}

void TestLongSleepWakeAlignment() {
    ThreeLevelTree tree(FairConfig(), UniformCost());
    for (std::size_t i = 0; i < 10000; ++i) {
        tree.scheduler.Submit(tree.leaf3, iosched::IoClass::SequentialRead, 1,
                              i);
    }

    std::size_t dispatched = 0;
    while (dispatched < 5000) {
        const auto io = tree.scheduler.DispatchNext();
        Check(io.has_value(), "single runnable leaf must remain work-conserving");
        if (!io.has_value()) {
            break;
        }
        ++dispatched;
    }
    const double asleep_vtime = tree.scheduler.VTime(tree.leaf1);
    const double clock = tree.scheduler.GlobalVirtualTime();
    CheckClose(asleep_vtime, 0.0, 1.0e-12,
               "sleeping leaf should have accumulated no service");
    Check(clock > 0.0, "global clock must advance while leaf3 is served");

    for (std::size_t i = 0; i < 10000; ++i) {
        tree.scheduler.Submit(tree.leaf1, iosched::IoClass::SequentialRead, 1,
                              i);
    }
    const double woke_vtime = tree.scheduler.VTime(tree.leaf1);
    Check(woke_vtime >= clock - 1.0e-9,
          "wake-up must monotonically align vtime to the global clock");
    CheckClose(woke_vtime, clock, 1.0e-9,
               "wake-up must not retain a long-sleep credit");

    std::vector<std::size_t> counts(5, 0);
    const std::vector<iosched::GroupId> leaves = FairLeaves(tree);
    for (std::size_t i = 0; i < 4000; ++i) {
        const auto io = tree.scheduler.DispatchNext();
        Check(io.has_value(), "two runnable leaves must make progress");
        if (!io.has_value()) {
            break;
        }
        for (std::size_t leaf = 0; leaf < leaves.size(); ++leaf) {
            if (io->group == leaves[leaf]) {
                ++counts[leaf];
                break;
            }
        }
    }

    const double leaf1_share = static_cast<double>(counts[0]) / 4000.0;
    const double leaf3_share = static_cast<double>(counts[2]) / 4000.0;
    CheckClose(leaf1_share, 0.4, 0.02, "sleeping leaf1 wake share");
    CheckClose(leaf3_share, 0.6, 0.02, "steady leaf3 share");
}

void TestDebtRepaymentAndNoStarvation() {
    iosched::SchedulerConfig config = FairConfig();
    config.tolerance_vtime = 150.0;

    iosched::CostModel model = UniformCost(10.0);
    model.base_us[static_cast<std::size_t>(iosched::IoClass::RandomWrite)] =
        60.0;

    iosched::HierarchicalIoScheduler scheduler(config, model);
    const auto root = scheduler.Root();
    const auto low_parent = scheduler.CreateGroup(
        root, {1000.0, {500.0, 0.5}});
    const auto low_service = scheduler.CreateGroup(
        low_parent, {10000.0, {500.0, 0.5}});
    const auto low_leaf = scheduler.CreateGroup(
        low_service, {10000.0, {500.0, 0.5}});
    const auto high_parent = scheduler.CreateGroup(
        root, {9000.0, {}});
    const auto high_service = scheduler.CreateGroup(
        high_parent, {10000.0, {}});
    const auto high_leaf = scheduler.CreateGroup(
        high_service, {10000.0, {}});

    scheduler.Submit(low_leaf, iosched::IoClass::RandomWrite, 1, 9001);
    for (std::size_t i = 0; i < 30000; ++i) {
        scheduler.Submit(low_leaf, iosched::IoClass::SequentialRead, 1, i);
        scheduler.Submit(high_leaf, iosched::IoClass::SequentialRead, 1, i);
    }

    const auto first = scheduler.DispatchNext();
    Check(first.has_value(), "burst request must dispatch");
    if (!first.has_value()) {
        return;
    }
    Check(first->group == low_leaf, "low-weight branch must be selected first");
    Check(first->used_burst, "large request must be accounted as burst");
    const double initial_debt = scheduler.Debt(low_leaf);
    Check(initial_debt > 0.0, "burst must create a debt ledger entry");
    Check(initial_debt <= 500.0 + 1.0e-9,
          "debt must not exceed the configured burst cap");

    double previous_debt = initial_debt;
    std::size_t low_served_while_repaying = 0;
    std::size_t high_served_while_repaying = 0;
    bool debt_cleared = false;
    for (std::size_t i = 0; i < 20000; ++i) {
        const auto io = scheduler.DispatchNext();
        if (!io.has_value()) {
            scheduler.AdvanceIdleTime(1.0);
            continue;
        }
        if (io->group == low_leaf) {
            ++low_served_while_repaying;
        } else if (io->group == high_leaf) {
            ++high_served_while_repaying;
        }
        const double debt = scheduler.Debt(low_leaf);
        Check(debt <= 500.0 + 1.0e-9,
              "debt ledger must never exceed the burst cap");
        Check(debt <= previous_debt + 1.0e-9 ||
                  io->group == low_leaf,
              "debt may only increase when the debtor is charged");
        if (io->group == low_leaf && !io->used_burst &&
            debt < previous_debt) {
            const double maximum_repayment =
                std::min(previous_debt, 0.5 * io->delta_vtime);
            CheckClose(previous_debt - debt, maximum_repayment, 0.02,
                       "debt repayment must respect repay_fraction");
        }
        previous_debt = debt;
        if (debt == 0.0) {
            debt_cleared = true;
            break;
        }
    }
    Check(debt_cleared, "debt must amortize to zero");
    Check(high_served_while_repaying > low_served_while_repaying * 4,
          "high-weight peer must not starve while debt is repaid");
    Check(low_served_while_repaying > 0,
          "debtor must receive bounded service during repayment");

    // The debt is gone; the long-run split must return to 10% / 90%.
    std::size_t low_count = 0;
    std::size_t high_count = 0;
    const std::size_t measured = 8000;
    for (std::size_t i = 0; i < measured; ++i) {
        const auto io = scheduler.DispatchNext();
        Check(io.has_value(), "post-repayment tree must remain runnable");
        if (!io.has_value()) {
            break;
        }
        if (io->group == low_leaf) {
            ++low_count;
        } else if (io->group == high_leaf) {
            ++high_count;
        }
    }
    const double low_share = static_cast<double>(low_count) / measured;
    const double high_share = static_cast<double>(high_count) / measured;
    CheckClose(low_share, 0.1, 0.02, "low-weight post-debt share");
    CheckClose(high_share, 0.9, 0.02, "high-weight post-debt share");
}

void TestLatencyFeedbackAndConvergence() {
    iosched::SchedulerConfig config;
    config.read_latency_target_us = 1000.0;
    config.write_latency_target_us = 2000.0;
    config.latency_headroom = 0.8;
    config.tail_percentile = 0.95;
    config.latency_window = 64;
    config.latency_min_samples = 16;
    config.rate_update_interval = 16;
    config.vrate_min = 0.25;
    config.vrate_max = 1.0;
    config.vrate_down_factor = 0.8;
    config.vrate_up_step = 0.02;

    iosched::HierarchicalIoScheduler scheduler(config, UniformCost(1.0));

    const double initial_rate = scheduler.Vrate();
    CheckClose(initial_rate, 1.0, 1.0e-12, "initial vrate");

    for (std::size_t i = 0; i < 320; ++i) {
        scheduler.ReportLatency(iosched::IoClass::SequentialRead, 2000.0);
        scheduler.ReportLatency(iosched::IoClass::SequentialWrite, 3000.0);
    }
    Check(scheduler.Vrate() < initial_rate,
          "sustained over-rlat/wlat tail must reduce vrate");
    Check(scheduler.Vrate() >= config.vrate_min - 1.0e-12,
          "vrate must respect the lower bound");

    const double throttled_rate = scheduler.Vrate();
    for (std::size_t i = 0; i < 2000; ++i) {
        scheduler.ReportLatency(iosched::IoClass::SequentialRead, 100.0);
        scheduler.ReportLatency(iosched::IoClass::SequentialWrite, 200.0);
    }
    Check(scheduler.Vrate() > throttled_rate,
          "ample latency margin must gradually restore vrate");
    CheckClose(scheduler.Vrate(), 1.0, 1.0e-12,
               "vrate must converge back to the configured maximum");

    // Verify the controller reacts to the p95 tail rather than an average:
    // ten percent slow completions still cross the read target.
    for (std::size_t i = 0; i < 640; ++i) {
        scheduler.ReportLatency(iosched::IoClass::SequentialRead,
                                (i % 10 == 0) ? 5000.0 : 100.0);
    }
    scheduler.UpdateRateFromLatency();
    Check(scheduler.ReadTailLatency() > config.read_latency_target_us,
          "p95 tail estimator must expose the slow completion cohort");
    Check(scheduler.Vrate() < 1.0,
          "tail-driven feedback must throttle despite a low mean latency");
}

void TestClosedLoopTailLatencyConvergence() {
    iosched::SchedulerConfig config;
    config.tolerance_vtime = 250.0;
    config.read_latency_target_us = 180.0;
    config.write_latency_target_us = 360.0;
    config.latency_headroom = 0.8;
    config.latency_window = 64;
    config.latency_min_samples = 16;
    config.rate_update_interval = 16;
    config.vrate_min = 0.2;
    config.vrate_max = 1.0;
    config.vrate_down_factor = 0.85;
    config.vrate_up_step = 0.02;
    config.tail_percentile = 0.95;

    iosched::CostModel model = UniformCost(20.0);
    iosched::HierarchicalIoScheduler scheduler(config, model);
    const auto root = scheduler.Root();
    const auto tenant = scheduler.CreateGroup(root, {5000.0, {}});
    const auto service = scheduler.CreateGroup(tenant, {5000.0, {}});
    std::vector<iosched::GroupId> leaves;
    for (int i = 0; i < 3; ++i) {
        leaves.push_back(scheduler.CreateGroup(service, {5000.0, {}}));
    }
    for (iosched::GroupId leaf : leaves) {
        for (std::size_t i = 0; i < 20000; ++i) {
            scheduler.Submit(leaf, iosched::IoClass::SequentialRead, 1, i);
        }
    }

    struct Completion {
        double time;
        double arrival;
        bool operator>(const Completion& other) const {
            return time > other.time;
        }
    };
    std::priority_queue<Completion, std::vector<Completion>,
                        std::greater<Completion>>
        completions;

    constexpr int kMaxOutstanding = 16;
    constexpr std::size_t kTargetCompletions = 30000;
    double now = 0.0;
    double device_free = 0.0;
    int outstanding = 0;
    std::size_t completed = 0;
    std::vector<double> latencies;
    std::vector<double> rate_samples;
    latencies.reserve(kTargetCompletions);
    rate_samples.reserve(kTargetCompletions);

    for (std::size_t iteration = 0;
         iteration < 200000 && completed < kTargetCompletions; ++iteration) {
        bool dispatched = false;
        while (outstanding < kMaxOutstanding) {
            const auto io = scheduler.DispatchNext();
            if (!io.has_value()) {
                break;
            }
            const double start = std::max(now, device_free);
            const double finish = start + io->cost_us;
            device_free = finish;
            completions.push(Completion{finish, now});
            ++outstanding;
            dispatched = true;
        }

        if (!completions.empty()) {
            const double next_time = completions.top().time;
            if (next_time > now) {
                now = next_time;
            }
            while (!completions.empty() &&
                   completions.top().time <= now + 1.0e-12) {
                const Completion completion = completions.top();
                completions.pop();
                --outstanding;
                const double latency = now - completion.arrival;
                latencies.push_back(latency);
                scheduler.ReportLatency(iosched::IoClass::SequentialRead,
                                        latency);
                ++completed;
            }
        } else if (!dispatched) {
            // The device is idle because virtual-time throttling is active.
            constexpr double kIdleSliceUs = 5.0;
            now += kIdleSliceUs;
            scheduler.AdvanceIdleTime(kIdleSliceUs);
        }
        if (completed % 16 == 0) {
            rate_samples.push_back(scheduler.Vrate());
        }
    }

    Check(completed >= 25000,
          "closed-loop device simulation must complete enough I/Os");
    Check(!latencies.empty(), "closed loop produced no latency samples");
    if (latencies.empty()) {
        return;
    }

    const double total_latency =
        std::accumulate(latencies.begin(), latencies.end(), 0.0);
    const double mean_latency =
        total_latency / static_cast<double>(latencies.size());
    Check(mean_latency <= config.read_latency_target_us,
          "mean end-to-end latency must stay under the read target");

    std::vector<double> steady_latencies(
        latencies.begin() + static_cast<std::ptrdiff_t>(latencies.size() / 2),
        latencies.end());
    std::sort(steady_latencies.begin(), steady_latencies.end());
    const double steady_p95 =
        steady_latencies[static_cast<std::size_t>(
            0.95 * static_cast<double>(steady_latencies.size() - 1))];
    Check(steady_p95 <= config.read_latency_target_us * 1.25,
          "steady-state p95 latency must converge near rlat target");

    const double rate_min = *std::min_element(rate_samples.begin(),
                                              rate_samples.end());
    const double rate_max = *std::max_element(rate_samples.begin(),
                                              rate_samples.end());
    Check(rate_min < 0.6,
          "closed loop must throttle vrate when the device queue builds");
    Check(rate_max > 0.7,
          "closed loop must recover vrate when latency margin returns");
    Check(scheduler.Vrate() > config.vrate_min &&
              scheduler.Vrate() <= config.vrate_max,
          "steady vrate must stay inside and above the configured floor");
    Check(scheduler.ReadTailLatency() <=
              config.read_latency_target_us * 1.5,
          "steady p95 estimator must remain bounded");
}

void TestWorkConservationWithoutIdleSibling() {
    iosched::SchedulerConfig config;
    config.tolerance_vtime = 0.0;
    config.vrate_initial = 1.0;
    config.vrate_min = 1.0;
    config.vrate_max = 1.0;

    iosched::HierarchicalIoScheduler scheduler(config, UniformCost(1.0));
    const auto root = scheduler.Root();
    const auto tenant = scheduler.CreateGroup(root, {5000.0, {}});
    const auto service = scheduler.CreateGroup(tenant, {5000.0, {}});
    const auto leaf = scheduler.CreateGroup(service, {5000.0, {}});

    const std::size_t requests = 5000;
    for (std::size_t i = 0; i < requests; ++i) {
        scheduler.Submit(leaf, iosched::IoClass::SequentialRead, 1, i);
    }

    std::size_t count = 0;
    for (; count < requests; ++count) {
        const auto io = scheduler.DispatchNext();
        if (!io.has_value()) {
            Fail("sole active leaf was throttled, wasting idle bandwidth");
            break;
        }
        CheckClose(io->leaf_hweight, 1.0, 1.0e-12,
                   "sole active leaf must own the whole root weight");
        CheckClose(io->delta_vtime, io->cost_us, 1.0e-12,
                   "sole active leaf virtual-time step");
    }
    Check(count == requests,
          "sole active leaf must consume 100% of the virtual-time budget");
}

}  // namespace

int main() {
    TestCostModel();
    TestHierarchicalWeightsAndRedistribution();
    TestWeightProportionalService();
    TestDynamicActivationReallocatesService();
    TestArbitraryDepthChain();
    TestLongSleepWakeAlignment();
    TestDebtRepaymentAndNoStarvation();
    TestLatencyFeedbackAndConvergence();
    TestClosedLoopTailLatencyConvergence();
    TestWorkConservationWithoutIdleSibling();

    if (failures == 0) {
        std::cout << "all hierarchical I/O scheduler tests passed\n";
        return 0;
    }
    std::cerr << failures << " test assertion(s) failed\n";
    return 1;
}
