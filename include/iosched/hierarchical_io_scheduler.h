#ifndef IOSCHED_HIERARCHICAL_IO_SCHEDULER_H
#define IOSCHED_HIERARCHICAL_IO_SCHEDULER_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace iosched {

using GroupId = std::uint64_t;

inline constexpr GroupId kInvalidGroup = 0;

enum class IoClass : std::uint8_t {
    SequentialRead = 0,
    SequentialWrite = 1,
    RandomRead = 2,
    RandomWrite = 3,
};

inline constexpr std::size_t kIoClassCount = 4;

// Linear service-cost model, expressed in device microseconds.  The four
// classes deliberately have independent base and per-page coefficients so a
// deployment can model read/write amplification and seek penalties separately.
struct CostModel {
    std::array<double, kIoClassCount> base_us{6.0, 10.0, 24.0, 32.0};
    std::array<double, kIoClassCount> per_page_us{0.5, 0.75, 0.9, 1.2};

    double Estimate(IoClass io_class, std::uint32_t pages) const;
};

// A node may temporarily run ahead of its normalized virtual-time budget by
// at most max_debt_vtime.  The debt is amortized at repay_fraction of the
// node's regular virtual-time charge per dispatched I/O until it reaches zero.
struct BurstConfig {
    double max_debt_vtime = 0.0;
    double repay_fraction = 0.5;
};

struct GroupConfig {
    double weight = 100.0;
    BurstConfig burst;
};

struct SchedulerConfig {
    // Maximum vtime lead that is treated as normal scheduling quantization.
    double tolerance_vtime = 0.0;

    // A newly runnable node is aligned to at least
    // global_vtime - wake_alignment_slack.  Zero is the conservative default
    // and prevents a long-sleeping group from accumulating service credit.
    double wake_alignment_slack = 0.0;

    double read_latency_target_us = 2000.0;
    double write_latency_target_us = 4000.0;

    // Tail feedback: a latency below headroom * target is considered healthy.
    double latency_headroom = 0.8;
    double tail_percentile = 0.95;
    std::size_t latency_window = 64;
    std::size_t latency_min_samples = 8;
    std::size_t rate_update_interval = 32;

    double vrate_initial = 1.0;
    double vrate_min = 0.25;
    double vrate_max = 1.0;
    double vrate_down_factor = 0.9;
    double vrate_up_step = 0.02;
};

struct DispatchResult {
    std::uint64_t sequence = 0;
    GroupId group = kInvalidGroup;
    IoClass io_class = IoClass::SequentialRead;
    std::uint32_t pages = 0;
    std::uint64_t tag = 0;

    double cost_us = 0.0;
    double leaf_hweight = 0.0;
    double delta_vtime = 0.0;
    double vtime_before = 0.0;
    double vtime_after = 0.0;
    double global_vtime_before = 0.0;
    double global_vtime_after = 0.0;
    double vrate = 1.0;
    double debt_after = 0.0;

    bool used_burst = false;
};

struct GroupSnapshot {
    GroupId id = kInvalidGroup;
    GroupId parent = kInvalidGroup;
    double weight = 0.0;
    double hweight_inuse = 0.0;
    double vtime = 0.0;
    double debt_vtime = 0.0;
    double served_cost_us = 0.0;
    std::uint64_t served_requests = 0;
    std::size_t children = 0;
    std::size_t queued_requests = 0;
    std::size_t subtree_queued_requests = 0;
    bool enabled = true;
    bool runnable = false;
    bool active = false;
};

// Hierarchical, work-conserving virtual-time I/O scheduler for one device.
//
// The caller owns the device queue.  DispatchNext() returns one eligible
// request; the scheduler accounts the modeled service cost immediately and
// advances its virtual clock by cost * vrate.  AdvanceIdleTime() is used when
// the device is idle or throttled so that the virtual clock can catch up.
class HierarchicalIoScheduler {
 public:
    explicit HierarchicalIoScheduler(SchedulerConfig config = {},
                                     CostModel cost_model = {});
    ~HierarchicalIoScheduler();

    HierarchicalIoScheduler(const HierarchicalIoScheduler&) = delete;
    HierarchicalIoScheduler& operator=(const HierarchicalIoScheduler&) = delete;
    HierarchicalIoScheduler(HierarchicalIoScheduler&&) noexcept;
    HierarchicalIoScheduler& operator=(HierarchicalIoScheduler&&) noexcept;

    GroupId Root() const;

    // parent must already exist.  Groups can be nested to arbitrary depth.
    GroupId CreateGroup(GroupId parent, GroupConfig config);

    // weight is restricted to [1, 10000].
    void SetWeight(GroupId group, double weight);

    // Disabling a group suspends its whole subtree without discarding queued
    // requests.  Re-enabling it re-activates any subtree that still has work.
    void SetActive(GroupId group, bool enabled);

    // Only leaf groups accept I/O.  Submission makes a leaf runnable and
    // refreshes sibling hweight_inuse values immediately.
    bool Submit(GroupId leaf, IoClass io_class, std::uint32_t pages,
                std::uint64_t tag = 0);

    // Returns the next eligible I/O in hierarchical virtual-time order.
    // std::nullopt means no work exists or every runnable path is currently
    // throttled.  In the latter case AdvanceIdleTime() can release the path.
    std::optional<DispatchResult> DispatchNext();

    // Models elapsed device/service time while no request was dispatched.
    // It advances the global virtual clock monotonically at the current vrate.
    void AdvanceIdleTime(double delta_us);

    // Tail-latency feedback is driven by completion samples.  Read and write
    // samples are kept separately so rlat and wlat thresholds do not mask one
    // another.
    void ReportLatency(IoClass io_class, double latency_us);
    void UpdateRateFromLatency();

    double GlobalVirtualTime() const;
    double Vrate() const;
    double ReadTailLatency() const;
    double WriteTailLatency() const;

    GroupSnapshot Snapshot(GroupId group) const;
    std::vector<GroupSnapshot> Snapshots() const;

    double HWeightInUse(GroupId group) const;
    double VTime(GroupId group) const;
    double Debt(GroupId group) const;
    std::size_t QueuedRequests(GroupId group) const;
    std::size_t SubtreeQueuedRequests(GroupId group) const;
    bool IsActive(GroupId group) const;

 private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace iosched

#endif  // IOSCHED_HIERARCHICAL_IO_SCHEDULER_H
