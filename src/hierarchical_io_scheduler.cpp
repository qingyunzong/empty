#include "iosched/hierarchical_io_scheduler.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace iosched {
namespace {

constexpr std::size_t kNoIndex = std::numeric_limits<std::size_t>::max();

bool Finite(double value) { return std::isfinite(value); }

void Require(bool condition, const char* message) {
    if (!condition) {
        throw std::invalid_argument(message);
    }
}

std::size_t ClassIndex(IoClass io_class) {
    const std::size_t index = static_cast<std::size_t>(io_class);
    if (index >= kIoClassCount) {
        throw std::invalid_argument("invalid I/O class");
    }
    return index;
}

bool IsRead(IoClass io_class) {
    return io_class == IoClass::SequentialRead ||
           io_class == IoClass::RandomRead;
}

double Percentile(const std::deque<double>& samples, double percentile) {
    if (samples.empty()) {
        return 0.0;
    }
    std::vector<double> sorted(samples.begin(), samples.end());
    std::sort(sorted.begin(), sorted.end());
    double position = percentile * static_cast<double>(sorted.size() - 1);
    const std::size_t lower =
        static_cast<std::size_t>(std::floor(std::max(0.0, position)));
    const std::size_t upper = std::min(lower + 1, sorted.size() - 1);
    const double fraction = std::max(0.0, position - static_cast<double>(lower));
    return sorted[lower] * (1.0 - fraction) + sorted[upper] * fraction;
}

}  // namespace

double CostModel::Estimate(IoClass io_class, std::uint32_t pages) const {
    if (pages == 0) {
        throw std::invalid_argument("pages must be positive");
    }
    const std::size_t index = ClassIndex(io_class);
    const double cost =
        base_us[index] + per_page_us[index] * static_cast<double>(pages);
    if (!Finite(cost) || cost <= 0.0) {
        throw std::invalid_argument("I/O cost must be finite and positive");
    }
    return cost;
}

struct HierarchicalIoScheduler::Impl {
    struct Request {
        IoClass io_class;
        std::uint32_t pages;
        std::uint64_t tag;
    };

    struct Node {
        GroupId id;
        std::size_t parent = kNoIndex;
        std::vector<std::size_t> children;
        double weight = 1.0;
        BurstConfig burst;
        bool enabled = true;
        bool runnable = false;
        bool active = false;

        double hweight_inuse = 0.0;
        double vtime = 0.0;
        double debt_vtime = 0.0;

        double served_cost_us = 0.0;
        std::uint64_t served_requests = 0;
        std::size_t subtree_pending = 0;
        std::deque<Request> queue;
    };

    explicit Impl(SchedulerConfig cfg, CostModel model)
        : config(std::move(cfg)), cost_model(std::move(model)) {
        ValidateConfig();
        Node root;
        root.id = 1;
        root.weight = 10000.0;
        nodes.push_back(std::move(root));
        vrate = config.vrate_initial;
        Refresh();
    }

    void ValidateConfig() {
        Require(Finite(config.tolerance_vtime) &&
                    config.tolerance_vtime >= 0.0,
                "tolerance_vtime must be finite and non-negative");
        Require(Finite(config.wake_alignment_slack) &&
                    config.wake_alignment_slack >= 0.0,
                "wake_alignment_slack must be finite and non-negative");
        Require(Finite(config.read_latency_target_us) &&
                    config.read_latency_target_us > 0.0,
                "read_latency_target_us must be positive");
        Require(Finite(config.write_latency_target_us) &&
                    config.write_latency_target_us > 0.0,
                "write_latency_target_us must be positive");
        Require(Finite(config.latency_headroom) &&
                    config.latency_headroom >= 0.0 &&
                    config.latency_headroom <= 1.0,
                "latency_headroom must be in [0, 1]");
        Require(Finite(config.tail_percentile) &&
                    config.tail_percentile > 0.0 &&
                    config.tail_percentile <= 1.0,
                "tail_percentile must be in (0, 1]");
        Require(config.latency_window > 0, "latency_window must be positive");
        Require(config.latency_min_samples > 0 &&
                    config.latency_min_samples <= config.latency_window,
                "latency_min_samples must be in [1, latency_window]");
        Require(config.rate_update_interval > 0,
                "rate_update_interval must be positive");
        Require(Finite(config.vrate_initial) &&
                    Finite(config.vrate_min) &&
                    Finite(config.vrate_max) &&
                    config.vrate_min > 0.0 &&
                    config.vrate_min <= config.vrate_max &&
                    config.vrate_initial >= config.vrate_min &&
                    config.vrate_initial <= config.vrate_max,
                "vrate bounds/initial value are invalid");
        Require(Finite(config.vrate_down_factor) &&
                    config.vrate_down_factor > 0.0 &&
                    config.vrate_down_factor <= 1.0,
                "vrate_down_factor must be in (0, 1]");
        Require(Finite(config.vrate_up_step) && config.vrate_up_step >= 0.0,
                "vrate_up_step must be non-negative");

        for (std::size_t i = 0; i < kIoClassCount; ++i) {
            Require(Finite(cost_model.base_us[i]) &&
                        cost_model.base_us[i] >= 0.0 &&
                        Finite(cost_model.per_page_us[i]) &&
                        cost_model.per_page_us[i] >= 0.0 &&
                        cost_model.base_us[i] + cost_model.per_page_us[i] > 0.0,
                    "cost model coefficients must be finite and non-negative");
        }
    }

    std::size_t IndexOf(GroupId id) const {
        if (id == kInvalidGroup || id > nodes.size()) {
            throw std::invalid_argument("unknown group id");
        }
        return static_cast<std::size_t>(id - 1);
    }

    Node& At(GroupId id) { return nodes[IndexOf(id)]; }
    const Node& At(GroupId id) const { return nodes[IndexOf(id)]; }

    static void ValidateWeight(double weight) {
        Require(Finite(weight) && weight >= 1.0 && weight <= 10000.0,
                "weight must be in [1, 10000]");
    }

    static void ValidateBurst(const BurstConfig& burst) {
        Require(Finite(burst.max_debt_vtime) && burst.max_debt_vtime >= 0.0,
                "max_debt_vtime must be finite and non-negative");
        Require(Finite(burst.repay_fraction) && burst.repay_fraction >= 0.0 &&
                    burst.repay_fraction <= 1.0,
                "repay_fraction must be in [0, 1]");
    }

    void Refresh() {
        if (nodes.empty()) {
            return;
        }

        // Child indices always follow their parent, so a reverse sweep
        // computes subtree runnability and demand in one pass.
        for (std::size_t reverse = nodes.size(); reverse > 0; --reverse) {
            Node& node = nodes[reverse - 1];
            node.subtree_pending = node.queue.size();
            for (std::size_t child : node.children) {
                node.subtree_pending += nodes[child].subtree_pending;
            }
            if (node.children.empty()) {
                node.runnable = node.enabled && !node.queue.empty();
            } else {
                node.runnable = node.enabled;
                if (node.runnable) {
                    node.runnable = false;
                    for (std::size_t child : node.children) {
                        if (nodes[child].runnable) {
                            node.runnable = true;
                            break;
                        }
                    }
                }
            }
        }

        AssignState(0, true, 1.0);
    }

    void AssignState(std::size_t index, bool ancestor_active,
                     double parent_hweight) {
        Node& node = nodes[index];
        const bool was_active = node.active;
        node.active = ancestor_active && node.enabled && node.runnable;

        if (node.active && !was_active) {
            // Monotonic wake-up alignment.  A group that slept while other
            // groups consumed bandwidth cannot bank that service as credit.
            const double floor =
                global_vtime - config.wake_alignment_slack;
            if (node.vtime < floor) {
                node.vtime = floor;
            }
        }

        if (!node.active) {
            node.hweight_inuse = 0.0;
            for (std::size_t child : node.children) {
                AssignState(child, false, 0.0);
            }
            return;
        }

        node.hweight_inuse = parent_hweight;
        if (node.children.empty()) {
            return;
        }

        double active_weight_sum = 0.0;
        for (std::size_t child : node.children) {
            const Node& child_node = nodes[child];
            if (child_node.enabled && child_node.runnable) {
                active_weight_sum += child_node.weight;
            }
        }

        for (std::size_t child : node.children) {
            Node& child_node = nodes[child];
            const bool child_will_be_active =
                child_node.enabled && child_node.runnable &&
                active_weight_sum > 0.0;
            const double child_hweight =
                child_will_be_active
                    ? node.hweight_inuse * child_node.weight / active_weight_sum
                    : 0.0;
            AssignState(child, node.active && child_will_be_active,
                        child_hweight);
        }
    }

    bool Eligible(const Node& node) const {
        if (node.hweight_inuse <= 0.0) {
            return false;
        }
        const double lead = node.vtime - global_vtime;
        if (lead <= config.tolerance_vtime) {
            return true;
        }
        if (node.burst.max_debt_vtime <= 0.0) {
            return false;
        }
        if (lead > config.tolerance_vtime + node.burst.max_debt_vtime) {
            return false;
        }
        return node.debt_vtime < node.burst.max_debt_vtime;
    }

    std::optional<std::size_t> Select(std::size_t index) const {
        const Node& node = nodes[index];
        if (!node.active || !Eligible(node)) {
            return std::nullopt;
        }
        if (node.children.empty()) {
            if (node.queue.empty()) {
                return std::nullopt;
            }
            return index;
        }

        std::optional<std::size_t> best;
        double best_vtime = std::numeric_limits<double>::infinity();
        GroupId best_id = std::numeric_limits<GroupId>::max();
        for (std::size_t child : node.children) {
            const Node& child_node = nodes[child];
            if (!child_node.active) {
                continue;
            }
            const auto candidate = Select(child);
            if (!candidate.has_value()) {
                continue;
            }
            if (child_node.vtime < best_vtime ||
                (child_node.vtime == best_vtime &&
                 child_node.id < best_id)) {
                best = candidate;
                best_vtime = child_node.vtime;
                best_id = child_node.id;
            }
        }
        return best;
    }

    void ApplyCharge(Node& node, double cost,
                     DispatchResult& result) {
        const double lead_before = node.vtime - global_vtime;
        const bool burst_dispatch = lead_before > config.tolerance_vtime;
        const double debt_before = node.debt_vtime;
        const double normal_delta = cost / node.hweight_inuse;

        node.vtime += normal_delta;
        node.served_cost_us += cost;
        ++node.served_requests;

        if (node.burst.max_debt_vtime > 0.0) {
            double newly_borrowed = 0.0;
            if (normal_delta > config.tolerance_vtime) {
                newly_borrowed = normal_delta - config.tolerance_vtime;
            } else if (burst_dispatch) {
                newly_borrowed = normal_delta;
            }
            if (newly_borrowed > 0.0) {
                node.debt_vtime =
                    std::min(node.burst.max_debt_vtime,
                             node.debt_vtime + newly_borrowed);
                result.used_burst = true;
            }
        }

        // Repay previously recorded debt at a bounded fraction of the current
        // virtual-time step.  The surcharge lowers the debtor's future
        // priority; it can never consume more than the outstanding ledger.
        if (debt_before > 0.0 && node.burst.repay_fraction > 0.0) {
            const double repayment =
                std::min(debt_before, node.burst.repay_fraction * normal_delta);
            node.vtime += repayment;
            node.debt_vtime =
                std::max(0.0, node.debt_vtime - repayment);
        }
    }

    void UpdateTailRate() {
        const double read_tail =
            read_latencies.size() >= config.latency_min_samples
                ? Percentile(read_latencies, config.tail_percentile)
                : 0.0;
        const double write_tail =
            write_latencies.size() >= config.latency_min_samples
                ? Percentile(write_latencies, config.tail_percentile)
                : 0.0;
        const bool have_read =
            read_latencies.size() >= config.latency_min_samples;
        const bool have_write =
            write_latencies.size() >= config.latency_min_samples;

        const bool over_target =
            (have_read && read_tail > config.read_latency_target_us) ||
            (have_write && write_tail > config.write_latency_target_us);
        const bool ample_margin =
            (have_read || have_write) &&
            (!have_read ||
             read_tail <= config.latency_headroom *
                              config.read_latency_target_us) &&
            (!have_write ||
             write_tail <= config.latency_headroom *
                               config.write_latency_target_us);

        if (over_target) {
            vrate = std::max(config.vrate_min,
                             vrate * config.vrate_down_factor);
        } else if (ample_margin && vrate < config.vrate_max) {
            vrate = std::min(config.vrate_max,
                             vrate + config.vrate_up_step);
        }
    }

    SchedulerConfig config;
    CostModel cost_model;
    std::vector<Node> nodes;
    double global_vtime = 0.0;
    double vrate = 1.0;
    std::uint64_t sequence = 0;
    std::size_t latency_samples_since_update = 0;
    std::deque<double> read_latencies;
    std::deque<double> write_latencies;
};

HierarchicalIoScheduler::HierarchicalIoScheduler(SchedulerConfig config,
                                                 CostModel cost_model)
    : impl_(std::make_unique<Impl>(std::move(config),
                                  std::move(cost_model))) {}

HierarchicalIoScheduler::~HierarchicalIoScheduler() = default;

HierarchicalIoScheduler::HierarchicalIoScheduler(
    HierarchicalIoScheduler&&) noexcept = default;

HierarchicalIoScheduler& HierarchicalIoScheduler::operator=(
    HierarchicalIoScheduler&&) noexcept = default;

GroupId HierarchicalIoScheduler::Root() const {
    return impl_->nodes.front().id;
}

GroupId HierarchicalIoScheduler::CreateGroup(GroupId parent,
                                              GroupConfig config) {
    Impl::ValidateWeight(config.weight);
    Impl::ValidateBurst(config.burst);
    const std::size_t parent_index = impl_->IndexOf(parent);
    if (!impl_->nodes[parent_index].queue.empty()) {
        throw std::logic_error(
            "cannot add a child to a leaf with queued requests");
    }

    Impl::Node node;
    node.id = static_cast<GroupId>(impl_->nodes.size() + 1);
    node.parent = parent_index;
    node.weight = config.weight;
    node.burst = config.burst;
    const GroupId id = node.id;
    impl_->nodes.push_back(std::move(node));
    impl_->nodes[parent_index].children.push_back(impl_->nodes.size() - 1);
    impl_->Refresh();
    return id;
}

void HierarchicalIoScheduler::SetWeight(GroupId group, double weight) {
    Impl::ValidateWeight(weight);
    impl_->At(group).weight = weight;
    impl_->Refresh();
}

void HierarchicalIoScheduler::SetActive(GroupId group, bool enabled) {
    impl_->At(group).enabled = enabled;
    impl_->Refresh();
}

bool HierarchicalIoScheduler::Submit(GroupId leaf, IoClass io_class,
                                     std::uint32_t pages, std::uint64_t tag) {
    const std::size_t index = impl_->IndexOf(leaf);
    Impl::Node& node = impl_->nodes[index];
    if (!node.children.empty()) {
        throw std::invalid_argument("I/O may only be submitted to leaf groups");
    }
    if (pages == 0) {
        throw std::invalid_argument("pages must be positive");
    }
    (void)impl_->cost_model.Estimate(io_class, pages);
    node.queue.push_back(Impl::Request{io_class, pages, tag});
    impl_->Refresh();
    return true;
}

std::optional<DispatchResult>
HierarchicalIoScheduler::DispatchNext() {
    impl_->Refresh();
    const auto leaf_index = impl_->Select(0);
    if (!leaf_index.has_value()) {
        return std::nullopt;
    }

    Impl::Node& leaf = impl_->nodes[*leaf_index];
    const Impl::Request request = leaf.queue.front();
    leaf.queue.pop_front();

    const double cost =
        impl_->cost_model.Estimate(request.io_class, request.pages);

    DispatchResult result;
    result.sequence = ++impl_->sequence;
    result.group = leaf.id;
    result.io_class = request.io_class;
    result.pages = request.pages;
    result.tag = request.tag;
    result.cost_us = cost;
    result.leaf_hweight = leaf.hweight_inuse;
    result.delta_vtime = cost / leaf.hweight_inuse;
    result.vtime_before = leaf.vtime;
    result.global_vtime_before = impl_->global_vtime;
    result.vrate = impl_->vrate;

    const std::size_t path_leaf = *leaf_index;
    std::size_t path_index = path_leaf;
    while (true) {
        Impl::Node& node = impl_->nodes[path_index];
        impl_->ApplyCharge(node, cost, result);
        if (node.parent == kNoIndex) {
            break;
        }
        path_index = node.parent;
    }

    impl_->global_vtime += cost * impl_->vrate;
    result.vtime_after = leaf.vtime;
    result.global_vtime_after = impl_->global_vtime;
    result.debt_after = leaf.debt_vtime;

    impl_->Refresh();
    return result;
}

void HierarchicalIoScheduler::AdvanceIdleTime(double delta_us) {
    Require(Finite(delta_us) && delta_us >= 0.0,
            "idle time must be finite and non-negative");
    impl_->global_vtime += delta_us * impl_->vrate;
}

void HierarchicalIoScheduler::ReportLatency(IoClass io_class,
                                             double latency_us) {
    ClassIndex(io_class);
    Require(Finite(latency_us) && latency_us >= 0.0,
            "latency must be finite and non-negative");

    auto& samples = IsRead(io_class) ? impl_->read_latencies
                                     : impl_->write_latencies;
    samples.push_back(latency_us);
    if (samples.size() > impl_->config.latency_window) {
        samples.pop_front();
    }

    ++impl_->latency_samples_since_update;
    if (impl_->latency_samples_since_update >=
        impl_->config.rate_update_interval) {
        impl_->latency_samples_since_update = 0;
        impl_->UpdateTailRate();
    }
}

void HierarchicalIoScheduler::UpdateRateFromLatency() {
    impl_->UpdateTailRate();
}

double HierarchicalIoScheduler::GlobalVirtualTime() const {
    return impl_->global_vtime;
}

double HierarchicalIoScheduler::Vrate() const { return impl_->vrate; }

double HierarchicalIoScheduler::ReadTailLatency() const {
    return Percentile(impl_->read_latencies, impl_->config.tail_percentile);
}

double HierarchicalIoScheduler::WriteTailLatency() const {
    return Percentile(impl_->write_latencies, impl_->config.tail_percentile);
}

GroupSnapshot HierarchicalIoScheduler::Snapshot(GroupId group) const {
    const std::size_t index = impl_->IndexOf(group);
    const Impl::Node& node = impl_->nodes[index];
    GroupSnapshot snapshot;
    snapshot.id = node.id;
    snapshot.parent =
        node.parent == kNoIndex ? kInvalidGroup : impl_->nodes[node.parent].id;
    snapshot.weight = node.weight;
    snapshot.hweight_inuse = node.hweight_inuse;
    snapshot.vtime = node.vtime;
    snapshot.debt_vtime = node.debt_vtime;
    snapshot.served_cost_us = node.served_cost_us;
    snapshot.served_requests = node.served_requests;
    snapshot.children = node.children.size();
    snapshot.queued_requests = node.queue.size();
    snapshot.subtree_queued_requests = node.subtree_pending;
    snapshot.enabled = node.enabled;
    snapshot.runnable = node.runnable;
    snapshot.active = node.active;
    return snapshot;
}

std::vector<GroupSnapshot> HierarchicalIoScheduler::Snapshots() const {
    std::vector<GroupSnapshot> snapshots;
    snapshots.reserve(impl_->nodes.size());
    for (const Impl::Node& node : impl_->nodes) {
        snapshots.push_back(Snapshot(node.id));
    }
    return snapshots;
}

double HierarchicalIoScheduler::HWeightInUse(GroupId group) const {
    return impl_->At(group).hweight_inuse;
}

double HierarchicalIoScheduler::VTime(GroupId group) const {
    return impl_->At(group).vtime;
}

double HierarchicalIoScheduler::Debt(GroupId group) const {
    return impl_->At(group).debt_vtime;
}

std::size_t HierarchicalIoScheduler::QueuedRequests(GroupId group) const {
    return impl_->At(group).queue.size();
}

std::size_t HierarchicalIoScheduler::SubtreeQueuedRequests(
    GroupId group) const {
    return impl_->At(group).subtree_pending;
}

bool HierarchicalIoScheduler::IsActive(GroupId group) const {
    return impl_->At(group).active;
}

}  // namespace iosched
