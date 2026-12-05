#include "mdpool/mdpool.hpp"

#include <cstdint>
#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool condition, const std::string& message) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::cerr << "CHECK FAILED: " << message << '\n';
  }
}

mdpool::DeviceConfig make_device(mdpool::Id id,
                                 std::uint64_t capacity,
                                 std::uint64_t durability,
                                 bool foreground,
                                 bool background,
                                 bool promote = false,
                                 std::string domain = "") {
  mdpool::DeviceConfig config;
  config.device_id = id;
  config.capacity_bytes = capacity;
  config.durability = durability;
  config.foreground_target = foreground;
  config.background_target = background;
  config.promote_target = promote;
  config.failure_domain = std::move(domain);
  return config;
}

std::set<mdpool::Id> placement_devices(
    const std::vector<mdpool::Placement>& placements) {
  std::set<mdpool::Id> devices;
  for (const mdpool::Placement& placement : placements) {
    devices.insert(placement.device_id);
  }
  return devices;
}

}  // namespace

// 1. Heterogeneous durability accumulation and explicit gap reporting.
void test_durability_weights() {
  mdpool::PoolEngine pool;
  check(pool.add_device(make_device(1, 1000, 2, true, false)), "add nvme");
  check(pool.add_device(make_device(2, 1000, 1, true, false)), "add ssd");
  check(pool.add_device(make_device(3, 1000, 1, false, true)), "add hdd a");
  check(pool.add_device(make_device(4, 1000, 0, false, false, true)),
        "add cache");

  auto replicated = mdpool::WriteRequest::replicated(
      10, 2, 100, 0, mdpool::DegradePolicy::RejectOnGap);
  mdpool::AllocationOutcome outcome = pool.allocate(replicated);
  check(outcome.ok, "foreground replication succeeds");
  check(!outcome.degraded, "foreground-only allocation is not layer-degraded");
  check(outcome.achieved_durability == 3, "weights 2 + 1 accumulate to 3");
  check(outcome.required_durability == 2,
        "default replicated durability equals replica count");
  auto devices = placement_devices(outcome.placements);
  check(devices.count(4) == 0,
        "durability=0 device never stores durable data");
  check(devices.size() == outcome.placements.size(),
        "no two shards share a device");

  // EC needs three distinct fault domains; foreground only has two devices.
  auto ec = mdpool::WriteRequest::erasureCoded(
      11, 2, 1, 100, 0, mdpool::DegradePolicy::RejectOnGap);
  mdpool::AllocationOutcome rejected = pool.allocate(ec);
  check(!rejected.ok, "EC rejected when foreground lacks fault domains");
  check(rejected.durability_gap > 0, "rejection reports a concrete gap");
  check(pool.device_status(1)->used_bytes == 100,
        "rolled back reservations on rejection");
  check(pool.device_status(2)->used_bytes == 100,
        "rejection leaves no partial reservation");

  ec.degrade_policy = mdpool::DegradePolicy::AllowFallback;
  mdpool::AllocationOutcome fell_back = pool.allocate(ec);
  check(fell_back.ok, "EC succeeds through pool-wide fallback");
  check(fell_back.degraded, "fallback flags layer degradation");
  check(fell_back.achieved_durability >= fell_back.required_durability,
        "fallback still meets durability weight");
  check(placement_devices(fell_back.placements).size() == 3,
        "EC shards land on three distinct devices");

  auto impossible = mdpool::WriteRequest::replicated(
      12, 2, 100, 4, mdpool::DegradePolicy::AllowFallback);
  mdpool::AllocationOutcome impossible_outcome = pool.allocate(impossible);
  check(!impossible_outcome.ok,
        "unreachable durability weight is rejected even with fallback");
  check(impossible_outcome.durability_gap == 1,
        "gap reports missing weight of one");
}

// 2. Foreground tier exhaustion drives deterministic fallback or rejection.
void test_foreground_exhaustion() {
  mdpool::PoolEngine pool;
  check(pool.add_device(make_device(1, 100, 1, true, false)), "fg a");
  check(pool.add_device(make_device(2, 100, 1, true, false)), "fg b");
  check(pool.add_device(make_device(3, 1000, 1, false, true)), "bg a");
  check(pool.add_device(make_device(4, 1000, 1, false, true)), "bg b");

  auto first = mdpool::WriteRequest::replicated(
      20, 2, 60, 0, mdpool::DegradePolicy::AllowFallback);
  check(pool.allocate(first).ok, "first stripe fills foreground partly");
  check(pool.device_status(1)->free_bytes == 40, "fg a remaining space");
  check(pool.device_status(2)->free_bytes == 40, "fg b remaining space");

  auto second = mdpool::WriteRequest::replicated(
      21, 2, 60, 0, mdpool::DegradePolicy::AllowFallback);
  mdpool::AllocationOutcome outcome = pool.allocate(second);
  check(outcome.ok, "second stripe falls back when foreground is full");
  check(outcome.degraded, "full foreground produces degraded placement");
  auto devices = placement_devices(outcome.placements);
  check(devices.count(3) == 1 && devices.count(4) == 1,
        "fallback uses healthy background devices");

  auto strict = mdpool::WriteRequest::replicated(
      22, 2, 60, 0, mdpool::DegradePolicy::RejectOnGap);
  check(!pool.allocate(strict).ok,
        "strict policy refuses instead of using background tier");
}

// 3. Failed and evacuating devices produce repair plans that restore the pool.
void test_failure_and_evacuation() {
  mdpool::PoolEngine pool;
  check(pool.add_device(make_device(1, 1000, 2, true, false)), "nvme");
  check(pool.add_device(make_device(2, 1000, 1, true, false)), "ssd");
  check(pool.add_device(make_device(3, 1000, 1, false, true)), "hdd a");
  check(pool.add_device(make_device(4, 1000, 1, false, true)), "hdd b");

  auto request = mdpool::WriteRequest::replicated(
      30, 2, 100, 2, mdpool::DegradePolicy::RejectOnGap);
  check(pool.allocate(request).ok, "stripe created across foreground tier");

  check(pool.mark_device(1, mdpool::DeviceState::Failed), "mark nvme failed");
  mdpool::StripeHealth unhealthy = pool.stripe_health(30);
  check(unhealthy.degraded && unhealthy.missing_shards == 1,
        "failed durable device degrades stripe");

  std::vector<mdpool::RepairTask> rebuild = pool.build_repair_plan(1);
  check(rebuild.size() == 1, "one rebuild task for lost shard");
  check(rebuild[0].kind == mdpool::RepairKind::Rebuild,
        "lost device triggers rebuild");
  check(rebuild[0].feasible, "replacement device is available");
  check(pool.execute_repair(rebuild[0]), "rebuild executes");
  mdpool::StripeHealth recovered = pool.stripe_health(30);
  check(!recovered.degraded, "stripe healthy after rebuild");
  check(recovered.current_durability >= recovered.required_durability,
        "rebuild restores required durability");
  check(pool.pool_health().degraded_stripes == 0,
        "whole pool meets durability after repair");

  const std::uint64_t ssd_before = pool.device_status(2)->used_bytes;
  check(pool.mark_device(2, mdpool::DeviceState::Evacuating),
        "mark ssd evacuating");
  check(!pool.stripe_health(30).degraded,
        "read-only evacuation does not itself degrade data");
  std::vector<mdpool::RepairTask> drain = pool.build_repair_plan(2);
  check(drain.size() == 1 && drain[0].kind == mdpool::RepairKind::Drain,
        "evacuation creates a drain task");
  check(pool.execute_repair(drain[0]), "drain executes");
  check(pool.device_status(2)->used_bytes < ssd_before,
        "drain frees space on evacuated device");
  check(!pool.stripe_health(30).degraded,
        "stripe stays healthy after evacuation");

  // Same failure domain cannot host two shards of one stripe.
  mdpool::PoolEngine domain_pool;
  check(domain_pool.add_device(
            make_device(10, 1000, 1, true, false, false, "rack-a")),
        "rack-a device one");
  check(domain_pool.add_device(
            make_device(11, 1000, 1, true, false, false, "rack-a")),
        "rack-a device two");
  check(domain_pool.add_device(
            make_device(12, 1000, 1, false, true, false, "rack-b")),
        "rack-b device");
  auto domain_request = mdpool::WriteRequest::replicated(
      31, 2, 100, 0, mdpool::DegradePolicy::AllowFallback);
  mdpool::AllocationOutcome domain_outcome =
      domain_pool.allocate(domain_request);
  check(domain_outcome.ok, "two distinct racks host the two replicas");
  auto domain_devices = placement_devices(domain_outcome.placements);
  check(domain_devices.count(10) + domain_devices.count(11) == 1,
        "same-rack devices never both host the stripe");
}

// 4. Cache-only state and evacuation must never be misread as data loss.
void test_no_false_degradation() {
  mdpool::PoolEngine pool;
  check(pool.add_device(make_device(1, 1000, 2, true, false)), "nvme");
  check(pool.add_device(make_device(2, 1000, 1, true, false)), "ssd");
  check(pool.add_device(make_device(3, 1000, 1, false, true)), "hdd");
  check(pool.add_device(make_device(4, 1000, 0, false, false, true)),
        "cache");

  auto request = mdpool::WriteRequest::replicated(
      40, 2, 100, 2, mdpool::DegradePolicy::RejectOnGap);
  check(pool.allocate(request).ok, "durable stripe created");
  const std::uint64_t durable_weight =
      pool.stripe_health(40).current_durability;

  pool.record_read(40, 1000);
  const mdpool::Id promotion = pool.plan_promotion(40);
  check(promotion != mdpool::kInvalidId, "hot read schedules promotion");
  check(pool.promotion_complete(promotion), "promotion completes");
  mdpool::StripeHealth with_cache = pool.stripe_health(40);
  check(!with_cache.degraded, "cache copy does not change durable health");
  check(with_cache.cache_copies == 1, "one non-durable cache copy exists");
  check(with_cache.current_durability == durable_weight,
        "cache copy contributes zero durability weight");

  check(pool.mark_device(4, mdpool::DeviceState::Failed),
        "cache device fails");
  mdpool::StripeHealth after_cache_loss = pool.stripe_health(40);
  check(!after_cache_loss.degraded,
        "losing a durability=0 copy is not data degradation");
  check(after_cache_loss.cache_copies == 0,
        "failed cache copy is purged from stripe");
  check(pool.pool_health().degraded_stripes == 0,
        "pool reports no degraded stripes after cache loss");

  check(pool.mark_device(1, mdpool::DeviceState::Evacuating),
        "durable device starts evacuation");
  check(!pool.stripe_health(40).degraded,
        "evacuating readable device is not a failed placement");
  check(pool.mark_device(1, mdpool::DeviceState::Failed),
        "evacuating device then fails");
  check(pool.stripe_health(40).degraded,
        "actual durable loss is still detected");
}

// 5. Rebalance dual-write lifecycle, promotion and cache eviction.
void test_rebalance_and_promotion() {
  mdpool::PoolEngine pool;
  check(pool.add_device(make_device(1, 1000, 1, true, false)), "nvme");
  check(pool.add_device(make_device(2, 1000, 1, true, false)), "ssd");
  check(pool.add_device(make_device(3, 1000, 1, false, true)), "hdd a");
  check(pool.add_device(make_device(4, 1000, 1, false, true)), "hdd b");
  check(pool.add_device(make_device(5, 1000, 0, false, false, true)),
        "cache");

  auto request = mdpool::WriteRequest::replicated(
      50, 2, 100, 0, mdpool::DegradePolicy::RejectOnGap);
  mdpool::AllocationOutcome outcome = pool.allocate(request);
  check(outcome.ok, "stripe starts on foreground devices");
  const std::uint64_t foreground_used =
      pool.device_status(1)->used_bytes + pool.device_status(2)->used_bytes;

  pool.record_read(50, 1000);
  std::vector<mdpool::Id> jobs = pool.plan_rebalance(5000, 2000, 10);
  check(jobs.size() == 2, "cold foreground shards each get migration jobs");
  check(pool.migration_jobs().size() == 2, "migration jobs are observable");

  check(pool.migration_begin_dual_write(jobs[0]), "dual write begins");
  check(!pool.stripe_health(50).degraded,
        "source remains authoritative during dual write");
  check(pool.migration_complete(jobs[0]), "first migration completes");
  check(pool.migration_begin_dual_write(jobs[1]), "second dual write begins");
  check(pool.migration_abort(jobs[1]), "second migration can abort safely");
  check(!pool.stripe_health(50).degraded,
        "aborted migration keeps source placement valid");

  const std::uint64_t remaining_foreground =
      pool.device_status(1)->used_bytes + pool.device_status(2)->used_bytes;
  check(remaining_foreground < foreground_used,
        "rebalance moved one shard off the foreground tier");
  check(pool.stripe_health(50).healthy_shards == 2,
        "both durable shards remain after rebalance");

  pool.record_read(50, 6000);
  mdpool::Id promotion = pool.plan_promotion(50);
  check(promotion != mdpool::kInvalidId,
        "hot read on slow tier schedules promotion");
  check(pool.promotion_complete(promotion), "promotion completes");
  check(pool.stripe_health(50).cache_copies == 1,
        "promotion creates a non-durable cache copy");
  check(pool.stripe_health(50).current_durability ==
            pool.stripe_health(50).required_durability,
        "promoted copy stays outside durability accounting");
  check(pool.evict_cache(1) == 1, "LRU cache eviction reclaims one copy");
  check(pool.stripe_health(50).cache_copies == 0,
        "eviction removes only the cache copy");
  check(!pool.stripe_health(50).degraded,
        "eviction never touches durable shards");
}

// 6. Repair becomes infeasible instead of silently fabricating coverage.
void test_infeasible_repair() {
  mdpool::PoolEngine pool;
  check(pool.add_device(make_device(1, 1000, 1, true, false)), "fg");
  check(pool.add_device(make_device(2, 1000, 1, false, true)), "bg");

  auto request = mdpool::WriteRequest::replicated(
      60, 2, 100, 0, mdpool::DegradePolicy::AllowFallback);
  check(pool.allocate(request).ok, "two replicas on two devices");
  check(pool.mark_device(1, mdpool::DeviceState::Failed), "fg fails");
  std::vector<mdpool::RepairTask> tasks = pool.build_repair_plan(1);
  check(tasks.size() == 1 && !tasks[0].feasible,
        "no replacement domain yields an infeasible repair plan");
  check(!pool.execute_repair(tasks[0]),
        "infeasible repair cannot mutate the stripe");
  check(pool.stripe_health(60).degraded, "stripe stays honestly degraded");
}

int main() {
  test_durability_weights();
  test_foreground_exhaustion();
  test_failure_and_evacuation();
  test_no_false_degradation();
  test_rebalance_and_promotion();
  test_infeasible_repair();

  std::cout << g_checks << " checks, " << g_failures << " failures\n";
  return g_failures == 0 ? 0 : 1;
}
