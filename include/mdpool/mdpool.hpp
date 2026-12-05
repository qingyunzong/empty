#ifndef MDPOOL_MDPOOL_HPP
#define MDPOOL_MDPOOL_HPP

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mdpool {

using Id = std::uint64_t;

inline constexpr Id kInvalidId = static_cast<Id>(-1);

enum class DeviceState {
  Healthy,
  Evacuating,
  Failed,
};

enum class DegradePolicy {
  RejectOnGap,
  AllowFallback,
};

enum class StripeMode {
  Replicated,
  ErasureCoded,
};

enum class JobState {
  Planned,
  DualWriting,
  Completed,
  Aborted,
};

enum class RepairKind {
  Drain,
  Rebuild,
};

struct DeviceConfig {
  Id device_id = kInvalidId;
  std::uint64_t capacity_bytes = 0;
  // 0 means a pure cache device: it never contributes durability.
  std::uint64_t durability = 1;
  bool foreground_target = false;
  bool background_target = false;
  bool promote_target = false;
  // Empty means the device gets a unique failure domain derived from its id.
  std::string failure_domain;
  std::uint64_t allocation_granularity = 1;
};

struct DeviceStatus {
  DeviceConfig config;
  DeviceState state = DeviceState::Healthy;
  std::uint64_t used_bytes = 0;
  std::uint64_t free_bytes = 0;
  std::uint64_t allocation_count = 0;
};

struct WriteRequest {
  Id stripe_id = kInvalidId;
  StripeMode mode = StripeMode::Replicated;
  std::uint32_t replicas = 0;
  std::uint32_t k = 0;
  std::uint32_t m = 0;
  std::uint64_t size_bytes = 0;
  // 0 selects the default: replicas for replication, m + 1 for erasure coding.
  std::uint64_t required_durability = 0;
  DegradePolicy degrade_policy = DegradePolicy::RejectOnGap;

  static WriteRequest replicated(
      Id stripe_id,
      std::uint32_t replica_count,
      std::uint64_t size_bytes,
      std::uint64_t required_durability = 0,
      DegradePolicy policy = DegradePolicy::RejectOnGap);

  static WriteRequest erasureCoded(
      Id stripe_id,
      std::uint32_t data_shards,
      std::uint32_t parity_shards,
      std::uint64_t size_bytes,
      std::uint64_t required_durability = 0,
      DegradePolicy policy = DegradePolicy::RejectOnGap);

  std::uint32_t shard_count() const;
};

struct Placement {
  std::uint32_t shard_index = 0;
  Id device_id = kInvalidId;
  std::uint64_t offset = 0;
  std::uint64_t size = 0;
  bool durable = true;
};

struct AllocationOutcome {
  bool ok = false;
  bool degraded = false;
  Id stripe_id = kInvalidId;
  StripeMode mode = StripeMode::Replicated;
  std::vector<Placement> placements;
  std::uint64_t achieved_durability = 0;
  std::uint64_t required_durability = 0;
  std::uint64_t durability_gap = 0;
  std::uint32_t shards_requested = 0;
  std::uint32_t shards_placed = 0;
  std::string reason;
};

struct MigrationJob {
  Id job_id = kInvalidId;
  Id stripe_id = kInvalidId;
  std::uint32_t shard_index = 0;
  Id source_device = kInvalidId;
  Id target_device = kInvalidId;
  std::uint64_t size_bytes = 0;
  JobState state = JobState::Planned;
};

struct PromotionJob {
  Id job_id = kInvalidId;
  Id stripe_id = kInvalidId;
  Id target_device = kInvalidId;
  std::uint64_t size_bytes = 0;
  JobState state = JobState::Planned;
};

struct RepairTask {
  Id task_id = kInvalidId;
  Id stripe_id = kInvalidId;
  Id device_id = kInvalidId;
  Id target_device = kInvalidId;
  std::uint32_t shard_index = 0;
  RepairKind kind = RepairKind::Rebuild;
  bool feasible = false;
  std::string reason;
};

struct StripeHealth {
  Id stripe_id = kInvalidId;
  bool exists = false;
  bool degraded = false;
  std::uint32_t required_shards = 0;
  std::uint32_t healthy_shards = 0;
  std::uint32_t missing_shards = 0;
  std::uint32_t cache_copies = 0;
  std::uint64_t required_durability = 0;
  std::uint64_t current_durability = 0;
  std::uint64_t durability_gap = 0;
};

struct PoolHealth {
  std::size_t total_stripes = 0;
  std::size_t healthy_stripes = 0;
  std::size_t degraded_stripes = 0;
  std::size_t cache_only_copies = 0;
  std::uint64_t total_capacity = 0;
  std::uint64_t used_bytes = 0;
  std::vector<Id> degraded_stripe_ids;
};

class PoolEngine {
 public:
  PoolEngine();
  ~PoolEngine();

  PoolEngine(const PoolEngine&) = delete;
  PoolEngine& operator=(const PoolEngine&) = delete;

  bool add_device(const DeviceConfig& config);
  bool mark_device(Id device_id, DeviceState state);
  std::optional<DeviceStatus> device_status(Id device_id) const;
  std::vector<Id> list_devices() const;

  AllocationOutcome allocate(const WriteRequest& request);
  void record_read(Id stripe_id, std::uint64_t now_ms);
  void record_write(Id stripe_id, std::uint64_t now_ms);

  // Cold extents on foreground devices are moved toward background_target.
  std::vector<Id> plan_rebalance(
      std::uint64_t now_ms,
      std::uint64_t cold_idle_ms,
      std::size_t max_jobs);
  const std::vector<MigrationJob>& migration_jobs() const;
  bool migration_begin_dual_write(Id job_id);
  bool migration_complete(Id job_id);
  bool migration_abort(Id job_id);

  // Hot reads on slow layers produce a non-durable copy on a cache device.
  Id plan_promotion(Id stripe_id);
  const std::vector<PromotionJob>& promotion_jobs() const;
  bool promotion_complete(Id job_id);
  bool promotion_abort(Id job_id);
  std::size_t evict_cache(std::size_t max_evictions);

  std::vector<RepairTask> build_repair_plan(Id device_id);
  bool execute_repair(const RepairTask& task);

  StripeHealth stripe_health(Id stripe_id) const;
  PoolHealth pool_health() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mdpool

#endif
