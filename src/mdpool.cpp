#include "mdpool/mdpool.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace mdpool {

namespace {

struct PlacementRec {
  std::uint32_t shard_index = 0;
  Id device_id = kInvalidId;
  std::uint64_t offset = 0;
  std::uint64_t size = 0;
};

struct CacheRec {
  Id device_id = kInvalidId;
  std::uint64_t offset = 0;
  std::uint64_t size = 0;
  std::uint64_t created_at = 0;
};

struct StripeRec {
  StripeMode mode = StripeMode::Replicated;
  std::uint32_t replicas = 0;
  std::uint32_t k = 0;
  std::uint32_t m = 0;
  std::uint64_t shard_bytes = 0;
  std::uint64_t required_durability = 0;
  std::vector<PlacementRec> shards;
  std::vector<CacheRec> caches;
  std::uint64_t last_read = 0;
  std::uint64_t last_write = 0;
  std::uint64_t read_count = 0;
};

struct DeviceRec {
  DeviceConfig cfg;
  DeviceState state = DeviceState::Healthy;
  std::uint64_t used_bytes = 0;
  std::uint64_t allocation_count = 0;
};

struct MigrationRec {
  MigrationJob job;
  std::uint64_t target_offset = 0;
};

struct PromotionRec {
  PromotionJob job;
  std::uint64_t target_offset = 0;
};

std::uint64_t align_up(std::uint64_t value, std::uint64_t granularity) {
  if (granularity <= 1) {
    return value;
  }
  const std::uint64_t remainder = value % granularity;
  if (remainder == 0) {
    return value;
  }
  return value + (granularity - remainder);
}

}  // namespace

struct PoolEngine::Impl {
  std::unordered_map<Id, DeviceRec> devices;
  std::unordered_map<Id, StripeRec> stripes;
  std::vector<MigrationRec> migrations;
  std::vector<PromotionRec> promotions;
  Id next_job_id = 1;
  std::uint64_t clock_ms = 0;

  std::string domain_for_id(Id device_id) const {
    auto found = devices.find(device_id);
    if (found == devices.end()) {
      return std::string{};
    }
    if (!found->second.cfg.failure_domain.empty()) {
      return found->second.cfg.failure_domain;
    }
    return "device:" + std::to_string(device_id);
  }

  std::uint64_t free_bytes(const DeviceRec& device) const {
    if (device.used_bytes >= device.cfg.capacity_bytes) {
      return 0;
    }
    return device.cfg.capacity_bytes - device.used_bytes;
  }

  bool reserve(DeviceRec& device,
               std::uint64_t size,
               std::uint64_t& offset) {
    const std::uint64_t aligned =
        align_up(device.used_bytes, device.cfg.allocation_granularity);
    if (aligned > device.cfg.capacity_bytes ||
        size > device.cfg.capacity_bytes - aligned) {
      return false;
    }
    offset = aligned;
    device.used_bytes = aligned + size;
    ++device.allocation_count;
    return true;
  }

  void release(DeviceRec& device, std::uint64_t offset, std::uint64_t size) {
    (void)offset;
    if (device.used_bytes >= size) {
      device.used_bytes -= size;
    } else {
      device.used_bytes = 0;
    }
    if (device.allocation_count > 0) {
      --device.allocation_count;
    }
  }

  std::vector<Id> sorted_device_ids() const {
    std::vector<Id> ids;
    ids.reserve(devices.size());
    for (const auto& entry : devices) {
      ids.push_back(entry.first);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
  }

  // Weighted round-robin over remaining free space. Repeated picks within one
  // allocation reduce the effective score, spreading shards across devices.
  Id wrr_pick(const std::vector<Id>& candidates,
              const std::unordered_set<std::string>& used_domains,
              const std::unordered_map<Id, std::uint64_t>& picks,
              std::uint64_t shard_size) {
    Id best = kInvalidId;
    std::uint64_t best_score = 0;
    std::uint64_t best_free = 0;
    for (Id id : candidates) {
      auto device_it = devices.find(id);
      if (device_it == devices.end()) {
        continue;
      }
      const DeviceRec& device = device_it->second;
      if (device.state != DeviceState::Healthy ||
          device.cfg.durability == 0) {
        continue;
      }
      if (used_domains.count(domain_for_id(id)) != 0) {
        continue;
      }
      const std::uint64_t free_space = free_bytes(device);
      if (free_space < shard_size) {
        continue;
      }
      std::uint64_t prior_picks = 0;
      auto pick_it = picks.find(id);
      if (pick_it != picks.end()) {
        prior_picks = pick_it->second;
      }
      const std::uint64_t score = free_space / (prior_picks + 1ULL);
      if (best == kInvalidId || score > best_score ||
          (score == best_score &&
           (free_space > best_free ||
            (free_space == best_free && id < best)))) {
        best_score = score;
        best_free = free_space;
        best = id;
      }
    }
    return best;
  }

  std::uint64_t durability_sum(const StripeRec& stripe) const {
    std::uint64_t total = 0;
    for (const PlacementRec& placement : stripe.shards) {
      auto device_it = devices.find(placement.device_id);
      if (device_it == devices.end() ||
          device_it->second.state == DeviceState::Failed) {
        continue;
      }
      total += device_it->second.cfg.durability;
    }
    return total;
  }

  std::vector<Id> foreground_candidates() const {
    std::vector<Id> result;
    for (Id id : sorted_device_ids()) {
      const DeviceRec& device = devices.at(id);
      if (device.cfg.foreground_target && device.cfg.durability > 0) {
        result.push_back(id);
      }
    }
    return result;
  }

  std::vector<Id> fallback_candidates() const {
    std::vector<Id> result;
    for (Id id : sorted_device_ids()) {
      const DeviceRec& device = devices.at(id);
      if (device.cfg.durability > 0) {
        result.push_back(id);
      }
    }
    return result;
  }

  bool validate_request(const WriteRequest& request, std::string& error) const {
    if (request.stripe_id == kInvalidId) {
      error = "invalid stripe id";
      return false;
    }
    if (stripes.find(request.stripe_id) != stripes.end()) {
      error = "stripe id already exists";
      return false;
    }
    if (request.shard_count() == 0) {
      error = "zero shards requested";
      return false;
    }
    if (request.size_bytes == 0) {
      error = "zero byte request";
      return false;
    }
    if (request.mode == StripeMode::ErasureCoded) {
      if (request.k == 0 || request.m == 0) {
        error = "erasure coding requires non-zero K and M";
        return false;
      }
    } else if (request.replicas == 0) {
      error = "replication requires at least one replica";
      return false;
    }
    return true;
  }

  AllocationOutcome fail(const WriteRequest& request,
                         std::uint32_t placed,
                         std::uint64_t achieved,
                         std::uint64_t required,
                         const std::vector<Placement>& partial,
                         const std::string& reason) const {
    AllocationOutcome outcome;
    outcome.ok = false;
    outcome.stripe_id = request.stripe_id;
    outcome.mode = request.mode;
    outcome.placements = partial;
    outcome.achieved_durability = achieved;
    outcome.required_durability = required;
    outcome.durability_gap = achieved >= required ? 0 : required - achieved;
    outcome.shards_requested = request.shard_count();
    outcome.shards_placed = placed;
    if (outcome.durability_gap == 0 && placed < request.shard_count()) {
      outcome.durability_gap =
          static_cast<std::uint64_t>(request.shard_count() - placed);
    }
    outcome.reason = reason;
    return outcome;
  }
};

WriteRequest WriteRequest::replicated(Id stripe_id,
                                      std::uint32_t replica_count,
                                      std::uint64_t size_bytes,
                                      std::uint64_t required_durability,
                                      DegradePolicy policy) {
  WriteRequest request;
  request.stripe_id = stripe_id;
  request.mode = StripeMode::Replicated;
  request.replicas = replica_count;
  request.size_bytes = size_bytes;
  request.required_durability = required_durability;
  request.degrade_policy = policy;
  return request;
}

WriteRequest WriteRequest::erasureCoded(Id stripe_id,
                                        std::uint32_t data_shards,
                                        std::uint32_t parity_shards,
                                        std::uint64_t size_bytes,
                                        std::uint64_t required_durability,
                                        DegradePolicy policy) {
  WriteRequest request;
  request.stripe_id = stripe_id;
  request.mode = StripeMode::ErasureCoded;
  request.k = data_shards;
  request.m = parity_shards;
  request.size_bytes = size_bytes;
  request.required_durability = required_durability;
  request.degrade_policy = policy;
  return request;
}

std::uint32_t WriteRequest::shard_count() const {
  if (mode == StripeMode::ErasureCoded) {
    return k + m;
  }
  return replicas;
}

PoolEngine::PoolEngine() : impl_(std::make_unique<Impl>()) {}
PoolEngine::~PoolEngine() = default;

bool PoolEngine::add_device(const DeviceConfig& config) {
  if (config.device_id == kInvalidId || config.capacity_bytes == 0) {
    return false;
  }
  if (impl_->devices.find(config.device_id) != impl_->devices.end()) {
    return false;
  }
  DeviceRec record;
  record.cfg = config;
  if (record.cfg.allocation_granularity == 0) {
    record.cfg.allocation_granularity = 1;
  }
  impl_->devices.emplace(config.device_id, std::move(record));
  return true;
}

bool PoolEngine::mark_device(Id device_id, DeviceState state) {
  auto device_it = impl_->devices.find(device_id);
  if (device_it == impl_->devices.end()) {
    return false;
  }
  device_it->second.state = state;
  if (state == DeviceState::Failed || state == DeviceState::Evacuating) {
    // Cache copies are non-durable; dropping them never degrades a stripe.
    for (auto& stripe_entry : impl_->stripes) {
      StripeRec& stripe = stripe_entry.second;
      stripe.caches.erase(
          std::remove_if(stripe.caches.begin(), stripe.caches.end(),
                         [this, device_id](const CacheRec& cache) {
                           if (cache.device_id != device_id) {
                             return false;
                           }
                           auto cache_device = impl_->devices.find(device_id);
                           if (cache_device != impl_->devices.end()) {
                             impl_->release(cache_device->second, cache.offset,
                                            cache.size);
                           }
                           return true;
                         }),
          stripe.caches.end());
    }
  }
  return true;
}

std::optional<DeviceStatus> PoolEngine::device_status(Id device_id) const {
  auto device_it = impl_->devices.find(device_id);
  if (device_it == impl_->devices.end()) {
    return std::nullopt;
  }
  const DeviceRec& device = device_it->second;
  DeviceStatus status;
  status.config = device.cfg;
  status.state = device.state;
  status.used_bytes = device.used_bytes;
  status.free_bytes = impl_->free_bytes(device);
  status.allocation_count = device.allocation_count;
  return status;
}

std::vector<Id> PoolEngine::list_devices() const {
  return impl_->sorted_device_ids();
}

AllocationOutcome PoolEngine::allocate(const WriteRequest& request) {
  std::string error;
  if (!impl_->validate_request(request, error)) {
    return impl_->fail(request, 0, 0, request.required_durability, {}, error);
  }

  const std::uint32_t shard_count = request.shard_count();
  const std::uint64_t required =
      request.required_durability == 0
          ? (request.mode == StripeMode::ErasureCoded
                 ? static_cast<std::uint64_t>(request.m + 1U)
                 : static_cast<std::uint64_t>(request.replicas))
          : request.required_durability;

  // Pending reservations: (device id, offset, size). They are rolled back if
  // the request is rejected, and finalized into a stripe only on success.
  struct Reservation {
    Id device_id;
    std::uint64_t offset;
    std::uint64_t size;
  };
  std::vector<Reservation> reservations;
  std::vector<Id> chosen;
  std::unordered_map<Id, std::uint64_t> picks;
  std::unordered_set<std::string> used_domains;

  auto rollback = [&]() {
    for (auto it = reservations.rbegin(); it != reservations.rend(); ++it) {
      auto device_it = impl_->devices.find(it->device_id);
      if (device_it != impl_->devices.end()) {
        impl_->release(device_it->second, it->offset, it->size);
      }
    }
    reservations.clear();
  };

  auto place = [&](const std::vector<Id>& candidates) -> Id {
    const Id picked =
        impl_->wrr_pick(candidates, used_domains, picks, request.size_bytes);
    if (picked == kInvalidId) {
      return kInvalidId;
    }
    DeviceRec& device = impl_->devices.at(picked);
    std::uint64_t offset = 0;
    if (!impl_->reserve(device, request.size_bytes, offset)) {
      return kInvalidId;
    }
    reservations.push_back(Reservation{picked, offset, request.size_bytes});
    chosen.push_back(picked);
    ++picks[picked];
    used_domains.insert(impl_->domain_for_id(picked));
    return picked;
  };

  bool used_fallback = false;

  // Pass 1: foreground target only.
  const std::vector<Id> foreground = impl_->foreground_candidates();
  for (std::uint32_t index = 0; index < shard_count; ++index) {
    if (place(foreground) == kInvalidId) {
      break;
    }
  }

  // Pass 2: healthy devices across the whole pool when allowed.
  if (chosen.size() < shard_count &&
      request.degrade_policy == DegradePolicy::AllowFallback) {
    const std::vector<Id> fallback = impl_->fallback_candidates();
    while (chosen.size() < shard_count) {
      if (place(fallback) == kInvalidId) {
        break;
      }
      const Id picked = chosen.back();
      if (!impl_->devices.at(picked).cfg.foreground_target) {
        used_fallback = true;
      }
    }
  }

  // Pass 3: if all shards fit but the durability weight is still short, try to
  // swap any foreground selection for a higher-weight unused pool device.
  std::uint64_t achieved = 0;
  for (Id id : chosen) {
    achieved += impl_->devices.at(id).cfg.durability;
  }
  if (achieved < required) {
    for (std::size_t slot = 0; slot < chosen.size() && achieved < required;
         ++slot) {
      const Id current = chosen[slot];
      const std::uint64_t current_weight =
          impl_->devices.at(current).cfg.durability;
      Id replacement = kInvalidId;
      std::uint64_t best_weight = current_weight;
      for (Id candidate : impl_->fallback_candidates()) {
        if (used_domains.count(impl_->domain_for_id(candidate)) != 0) {
          continue;
        }
        const DeviceRec& candidate_device = impl_->devices.at(candidate);
        if (impl_->free_bytes(candidate_device) < request.size_bytes) {
          continue;
        }
        if (candidate_device.cfg.durability > best_weight) {
          best_weight = candidate_device.cfg.durability;
          replacement = candidate;
        }
      }
      if (replacement == kInvalidId) {
        continue;
      }
      auto current_it = std::find(chosen.begin(), chosen.end(), current);
      auto reservation_it = std::find_if(
          reservations.begin(), reservations.end(),
          [current](const Reservation& item) {
            return item.device_id == current;
          });
      impl_->release(impl_->devices.at(current), reservation_it->offset,
                     reservation_it->size);
      std::uint64_t new_offset = 0;
      if (!impl_->reserve(impl_->devices.at(replacement),
                          request.size_bytes, new_offset)) {
        if (!impl_->reserve(impl_->devices.at(current), request.size_bytes,
                            reservation_it->offset)) {
          rollback();
          return impl_->fail(request, 0, 0, required, {},
                             "internal reservation failure");
        }
        continue;
      }
      used_domains.erase(impl_->domain_for_id(current));
      used_domains.insert(impl_->domain_for_id(replacement));
      picks[current] = picks[current] > 0 ? picks[current] - 1 : 0;
      ++picks[replacement];
      *current_it = replacement;
      reservation_it->device_id = replacement;
      reservation_it->offset = new_offset;
      if (!impl_->devices.at(replacement).cfg.foreground_target) {
        used_fallback = true;
      }
      achieved += best_weight - current_weight;
    }
  }

  const std::uint32_t placed =
      static_cast<std::uint32_t>(chosen.size());
  if (placed < shard_count || achieved < required) {
    rollback();
    std::string reason;
    if (request.degrade_policy == DegradePolicy::RejectOnGap) {
      reason = "foreground target cannot satisfy durability request";
    } else {
      reason = "pool has insufficient healthy durable capacity";
    }
    return impl_->fail(request, placed, achieved, required, {}, reason);
  }

  StripeRec stripe;
  stripe.mode = request.mode;
  stripe.replicas = request.replicas;
  stripe.k = request.k;
  stripe.m = request.m;
  stripe.shard_bytes = request.size_bytes;
  stripe.required_durability = required;
  stripe.last_read = impl_->clock_ms;
  stripe.last_write = impl_->clock_ms;

  AllocationOutcome outcome;
  outcome.ok = true;
  outcome.degraded = used_fallback;
  outcome.stripe_id = request.stripe_id;
  outcome.mode = request.mode;
  outcome.achieved_durability = achieved;
  outcome.required_durability = required;
  outcome.shards_requested = shard_count;
  outcome.shards_placed = shard_count;
  for (std::uint32_t index = 0; index < shard_count; ++index) {
    const auto& reservation = reservations[index];
    stripe.shards.push_back(PlacementRec{
        index, reservation.device_id, reservation.offset, reservation.size});
    Placement placement;
    placement.shard_index = index;
    placement.device_id = reservation.device_id;
    placement.offset = reservation.offset;
    placement.size = reservation.size;
    placement.durable = true;
    outcome.placements.push_back(placement);
  }
  impl_->stripes.emplace(request.stripe_id, std::move(stripe));
  return outcome;
}

void PoolEngine::record_read(Id stripe_id, std::uint64_t now_ms) {
  auto it = impl_->stripes.find(stripe_id);
  if (it == impl_->stripes.end()) {
    return;
  }
  it->second.last_read = now_ms;
  ++it->second.read_count;
  impl_->clock_ms = std::max(impl_->clock_ms, now_ms);
}

void PoolEngine::record_write(Id stripe_id, std::uint64_t now_ms) {
  auto it = impl_->stripes.find(stripe_id);
  if (it == impl_->stripes.end()) {
    return;
  }
  it->second.last_write = now_ms;
  impl_->clock_ms = std::max(impl_->clock_ms, now_ms);
}

std::vector<Id> PoolEngine::plan_rebalance(std::uint64_t now_ms,
                                           std::uint64_t cold_idle_ms,
                                           std::size_t max_jobs) {
  impl_->clock_ms = std::max(impl_->clock_ms, now_ms);
  std::vector<Id> created;
  std::size_t planned = 0;

  auto has_active_job = [&](Id stripe_id, std::uint32_t shard_index) {
    return std::any_of(
        impl_->migrations.begin(), impl_->migrations.end(),
        [&](const MigrationRec& record) {
          return record.job.stripe_id == stripe_id &&
                 record.job.shard_index == shard_index &&
                 (record.job.state == JobState::Planned ||
                  record.job.state == JobState::DualWriting);
        });
  };

  std::vector<Id> stripe_ids;
  stripe_ids.reserve(impl_->stripes.size());
  for (const auto& entry : impl_->stripes) {
    stripe_ids.push_back(entry.first);
  }
  std::sort(stripe_ids.begin(), stripe_ids.end());

  for (Id stripe_id : stripe_ids) {
    if (planned >= max_jobs) {
      break;
    }
    StripeRec& stripe = impl_->stripes.at(stripe_id);
    if (now_ms < stripe.last_read ||
        now_ms - stripe.last_read < cold_idle_ms) {
      continue;
    }
    for (const PlacementRec& shard : stripe.shards) {
      if (planned >= max_jobs) {
        break;
      }
      if (has_active_job(stripe_id, shard.shard_index)) {
        continue;
      }
      auto source_it = impl_->devices.find(shard.device_id);
      if (source_it == impl_->devices.end() ||
          !source_it->second.cfg.foreground_target) {
        continue;
      }

      std::unordered_set<std::string> used_domains;
      for (const PlacementRec& other : stripe.shards) {
        auto other_device = impl_->devices.find(other.device_id);
        if (other_device != impl_->devices.end() &&
            other_device->second.state != DeviceState::Failed) {
          used_domains.insert(
              impl_->domain_for_id(other.device_id));
        }
      }

      Id target = kInvalidId;
      std::uint64_t best_free = 0;
      for (Id candidate_id : impl_->sorted_device_ids()) {
        const DeviceRec& candidate = impl_->devices.at(candidate_id);
        if (candidate.state != DeviceState::Healthy ||
            !candidate.cfg.background_target ||
            candidate.cfg.durability == 0) {
          continue;
        }
        if (used_domains.count(impl_->domain_for_id(candidate_id)) != 0) {
          continue;
        }
        const std::uint64_t free_space = impl_->free_bytes(candidate);
        if (free_space < shard.size || free_space <= best_free) {
          continue;
        }
        const std::uint64_t projected =
            impl_->durability_sum(stripe) -
                source_it->second.cfg.durability +
                candidate.cfg.durability;
        if (projected < stripe.required_durability) {
          continue;
        }
        best_free = free_space;
        target = candidate_id;
      }
      if (target == kInvalidId) {
        continue;
      }

      MigrationRec record;
      record.job.job_id = impl_->next_job_id++;
      record.job.stripe_id = stripe_id;
      record.job.shard_index = shard.shard_index;
      record.job.source_device = shard.device_id;
      record.job.target_device = target;
      record.job.size_bytes = shard.size;
      record.job.state = JobState::Planned;
      created.push_back(record.job.job_id);
      impl_->migrations.push_back(std::move(record));
      ++planned;
    }
  }
  return created;
}

const std::vector<MigrationJob>& PoolEngine::migration_jobs() const {
  static thread_local std::vector<MigrationJob> view;
  view.clear();
  view.reserve(impl_->migrations.size());
  for (const MigrationRec& record : impl_->migrations) {
    view.push_back(record.job);
  }
  return view;
}

bool PoolEngine::migration_begin_dual_write(Id job_id) {
  auto it = std::find_if(
      impl_->migrations.begin(), impl_->migrations.end(),
      [job_id](const MigrationRec& record) {
        return record.job.job_id == job_id;
      });
  if (it == impl_->migrations.end() || it->job.state != JobState::Planned) {
    return false;
  }
  auto target_it = impl_->devices.find(it->job.target_device);
  if (target_it == impl_->devices.end() ||
      target_it->second.state != DeviceState::Healthy) {
    return false;
  }
  std::uint64_t offset = 0;
  if (!impl_->reserve(target_it->second, it->job.size_bytes, offset)) {
    return false;
  }
  it->target_offset = offset;
  it->job.state = JobState::DualWriting;
  return true;
}

bool PoolEngine::migration_complete(Id job_id) {
  auto it = std::find_if(
      impl_->migrations.begin(), impl_->migrations.end(),
      [job_id](const MigrationRec& record) {
        return record.job.job_id == job_id;
      });
  if (it == impl_->migrations.end() ||
      it->job.state != JobState::DualWriting) {
    return false;
  }
  auto stripe_it = impl_->stripes.find(it->job.stripe_id);
  if (stripe_it == impl_->stripes.end()) {
    return false;
  }
  StripeRec& stripe = stripe_it->second;
  auto shard_it = std::find_if(
      stripe.shards.begin(), stripe.shards.end(),
      [&](const PlacementRec& shard) {
        return shard.shard_index == it->job.shard_index &&
               shard.device_id == it->job.source_device;
      });
  if (shard_it == stripe.shards.end()) {
    return false;
  }
  auto source_it = impl_->devices.find(it->job.source_device);
  if (source_it != impl_->devices.end()) {
    impl_->release(source_it->second, shard_it->offset, shard_it->size);
  }
  shard_it->device_id = it->job.target_device;
  shard_it->offset = it->target_offset;
  shard_it->size = it->job.size_bytes;
  it->job.state = JobState::Completed;
  return true;
}

bool PoolEngine::migration_abort(Id job_id) {
  auto it = std::find_if(
      impl_->migrations.begin(), impl_->migrations.end(),
      [job_id](const MigrationRec& record) {
        return record.job.job_id == job_id;
      });
  if (it == impl_->migrations.end() ||
      (it->job.state != JobState::Planned &&
       it->job.state != JobState::DualWriting)) {
    return false;
  }
  if (it->job.state == JobState::DualWriting) {
    auto target_it = impl_->devices.find(it->job.target_device);
    if (target_it != impl_->devices.end()) {
      impl_->release(target_it->second, it->target_offset,
                     it->job.size_bytes);
    }
  }
  it->job.state = JobState::Aborted;
  return true;
}

Id PoolEngine::plan_promotion(Id stripe_id) {
  auto stripe_it = impl_->stripes.find(stripe_id);
  if (stripe_it == impl_->stripes.end() ||
      stripe_it->second.read_count == 0) {
    return kInvalidId;
  }
  StripeRec& stripe = stripe_it->second;
  if (!stripe.caches.empty()) {
    return kInvalidId;
  }
  const bool active_promotion = std::any_of(
      impl_->promotions.begin(), impl_->promotions.end(),
      [stripe_id](const PromotionRec& record) {
        return record.job.stripe_id == stripe_id &&
               (record.job.state == JobState::Planned ||
                record.job.state == JobState::DualWriting);
      });
  if (active_promotion) {
    return kInvalidId;
  }

  std::unordered_set<Id> durable_devices;
  for (const PlacementRec& shard : stripe.shards) {
    durable_devices.insert(shard.device_id);
  }

  Id target = kInvalidId;
  std::uint64_t best_free = 0;
  for (Id candidate_id : impl_->sorted_device_ids()) {
    const DeviceRec& candidate = impl_->devices.at(candidate_id);
    if (candidate.state != DeviceState::Healthy ||
        candidate.cfg.durability != 0 ||
        (!candidate.cfg.promote_target &&
         !candidate.cfg.foreground_target)) {
      continue;
    }
    if (durable_devices.count(candidate_id) != 0) {
      continue;
    }
    const std::uint64_t free_space = impl_->free_bytes(candidate);
    if (free_space < stripe.shard_bytes || free_space <= best_free) {
      continue;
    }
    best_free = free_space;
    target = candidate_id;
  }
  if (target == kInvalidId) {
    return kInvalidId;
  }

  PromotionRec record;
  record.job.job_id = impl_->next_job_id++;
  record.job.stripe_id = stripe_id;
  record.job.target_device = target;
  record.job.size_bytes = stripe.shard_bytes;
  record.job.state = JobState::Planned;
  const Id job_id = record.job.job_id;
  impl_->promotions.push_back(std::move(record));
  return job_id;
}

const std::vector<PromotionJob>& PoolEngine::promotion_jobs() const {
  static thread_local std::vector<PromotionJob> view;
  view.clear();
  view.reserve(impl_->promotions.size());
  for (const PromotionRec& record : impl_->promotions) {
    view.push_back(record.job);
  }
  return view;
}

bool PoolEngine::promotion_complete(Id job_id) {
  auto it = std::find_if(
      impl_->promotions.begin(), impl_->promotions.end(),
      [job_id](const PromotionRec& record) {
        return record.job.job_id == job_id;
      });
  if (it == impl_->promotions.end() || it->job.state != JobState::Planned) {
    return false;
  }
  auto stripe_it = impl_->stripes.find(it->job.stripe_id);
  if (stripe_it == impl_->stripes.end()) {
    return false;
  }
  auto target_it = impl_->devices.find(it->job.target_device);
  if (target_it == impl_->devices.end() ||
      target_it->second.state != DeviceState::Healthy) {
    return false;
  }
  std::uint64_t offset = 0;
  if (!impl_->reserve(target_it->second, it->job.size_bytes, offset)) {
    return false;
  }
  it->target_offset = offset;
  it->job.state = JobState::Completed;
  stripe_it->second.caches.push_back(CacheRec{
      it->job.target_device, offset, it->job.size_bytes, impl_->clock_ms});
  return true;
}

bool PoolEngine::promotion_abort(Id job_id) {
  auto it = std::find_if(
      impl_->promotions.begin(), impl_->promotions.end(),
      [job_id](const PromotionRec& record) {
        return record.job.job_id == job_id;
      });
  if (it == impl_->promotions.end() || it->job.state != JobState::Planned) {
    return false;
  }
  it->job.state = JobState::Aborted;
  return true;
}

std::size_t PoolEngine::evict_cache(std::size_t max_evictions) {
  struct Entry {
    Id stripe_id;
    std::size_t index;
    std::uint64_t created_at;
  };
  std::vector<Entry> entries;
  for (auto& stripe_entry : impl_->stripes) {
    StripeRec& stripe = stripe_entry.second;
    for (std::size_t index = 0; index < stripe.caches.size(); ++index) {
      entries.push_back(
          Entry{stripe_entry.first, index, stripe.caches[index].created_at});
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const Entry& left, const Entry& right) {
              if (left.created_at != right.created_at) {
                return left.created_at < right.created_at;
              }
              if (left.stripe_id != right.stripe_id) {
                return left.stripe_id < right.stripe_id;
              }
              return left.index < right.index;
            });
  std::size_t evicted = 0;
  for (const Entry& entry : entries) {
    if (evicted >= max_evictions) {
      break;
    }
    StripeRec& stripe = impl_->stripes.at(entry.stripe_id);
    const CacheRec cache = stripe.caches[entry.index];
    auto device_it = impl_->devices.find(cache.device_id);
    if (device_it != impl_->devices.end()) {
      impl_->release(device_it->second, cache.offset, cache.size);
    }
    stripe.caches.erase(stripe.caches.begin() +
                        static_cast<std::ptrdiff_t>(entry.index));
    ++evicted;
  }
  return evicted;
}

std::vector<RepairTask> PoolEngine::build_repair_plan(Id device_id) {
  std::vector<RepairTask> tasks;
  auto device_it = impl_->devices.find(device_id);
  if (device_it == impl_->devices.end() ||
      (device_it->second.state != DeviceState::Failed &&
       device_it->second.state != DeviceState::Evacuating)) {
    return tasks;
  }
  const bool failed =
      device_it->second.state == DeviceState::Failed;

  std::vector<Id> stripe_ids;
  stripe_ids.reserve(impl_->stripes.size());
  for (const auto& entry : impl_->stripes) {
    stripe_ids.push_back(entry.first);
  }
  std::sort(stripe_ids.begin(), stripe_ids.end());

  for (Id stripe_id : stripe_ids) {
    StripeRec& stripe = impl_->stripes.at(stripe_id);
    for (const PlacementRec& shard : stripe.shards) {
      if (shard.device_id != device_id) {
        continue;
      }
      std::unordered_set<std::string> used_domains;
      std::uint64_t current_durability = 0;
      for (const PlacementRec& other : stripe.shards) {
        if (other.shard_index == shard.shard_index) {
          continue;
        }
        auto other_device = impl_->devices.find(other.device_id);
        if (other_device == impl_->devices.end() ||
            other_device->second.state == DeviceState::Failed) {
          continue;
        }
        used_domains.insert(impl_->domain_for_id(other.device_id));
        current_durability += other_device->second.cfg.durability;
      }

      Id target = kInvalidId;
      std::uint64_t best_free = 0;
      for (Id candidate_id : impl_->sorted_device_ids()) {
        const DeviceRec& candidate = impl_->devices.at(candidate_id);
        if (candidate.state != DeviceState::Healthy ||
            candidate.cfg.durability == 0) {
          continue;
        }
        if (used_domains.count(impl_->domain_for_id(candidate_id)) != 0) {
          continue;
        }
        const std::uint64_t free_space = impl_->free_bytes(candidate);
        if (free_space < shard.size || free_space <= best_free) {
          continue;
        }
        best_free = free_space;
        target = candidate_id;
      }

      RepairTask task;
      task.task_id = impl_->next_job_id++;
      task.stripe_id = stripe_id;
      task.device_id = device_id;
      task.target_device = target;
      task.shard_index = shard.shard_index;
      task.kind = failed ? RepairKind::Rebuild : RepairKind::Drain;
      if (target == kInvalidId) {
        task.feasible = false;
        task.reason = "no healthy durable device outside occupied fault domains";
      } else {
        const std::uint64_t projected =
            current_durability + impl_->devices.at(target).cfg.durability;
        task.feasible = projected >= stripe.required_durability;
        if (!task.feasible) {
          task.reason =
              "repair cannot restore required durability weight";
        }
      }
      tasks.push_back(task);
    }
  }
  return tasks;
}

bool PoolEngine::execute_repair(const RepairTask& task) {
  if (!task.feasible || task.target_device == kInvalidId) {
    return false;
  }
  auto device_it = impl_->devices.find(task.device_id);
  if (device_it == impl_->devices.end()) {
    return false;
  }
  auto stripe_it = impl_->stripes.find(task.stripe_id);
  if (stripe_it == impl_->stripes.end()) {
    return false;
  }
  StripeRec& stripe = stripe_it->second;
  auto shard_it = std::find_if(
      stripe.shards.begin(), stripe.shards.end(),
      [&](const PlacementRec& shard) {
        return shard.shard_index == task.shard_index &&
               shard.device_id == task.device_id;
      });
  if (shard_it == stripe.shards.end()) {
    return false;
  }
  auto target_it = impl_->devices.find(task.target_device);
  if (target_it == impl_->devices.end() ||
      target_it->second.state != DeviceState::Healthy ||
      target_it->second.cfg.durability == 0) {
    return false;
  }
  for (const PlacementRec& other : stripe.shards) {
    if (other.shard_index == shard_it->shard_index) {
      continue;
    }
    auto other_device = impl_->devices.find(other.device_id);
    if (other_device != impl_->devices.end() &&
        other_device->second.state != DeviceState::Failed &&
        impl_->domain_for_id(other.device_id) ==
            impl_->domain_for_id(task.target_device)) {
      return false;
    }
  }

  const std::uint64_t size = shard_it->size;
  if (device_it->second.state == DeviceState::Evacuating) {
    impl_->release(device_it->second, shard_it->offset, size);
  }
  std::uint64_t offset = 0;
  if (!impl_->reserve(target_it->second, size, offset)) {
    return false;
  }
  shard_it->device_id = task.target_device;
  shard_it->offset = offset;
  shard_it->size = size;
  return true;
}

StripeHealth PoolEngine::stripe_health(Id stripe_id) const {
  StripeHealth health;
  health.stripe_id = stripe_id;
  auto stripe_it = impl_->stripes.find(stripe_id);
  if (stripe_it == impl_->stripes.end()) {
    return health;
  }
  const StripeRec& stripe = stripe_it->second;
  health.exists = true;
  health.required_shards =
      static_cast<std::uint32_t>(stripe.shards.size());
  health.required_durability = stripe.required_durability;
  for (const PlacementRec& shard : stripe.shards) {
    auto device_it = impl_->devices.find(shard.device_id);
    if (device_it == impl_->devices.end() ||
        device_it->second.state == DeviceState::Failed) {
      ++health.missing_shards;
      continue;
    }
    ++health.healthy_shards;
    health.current_durability += device_it->second.cfg.durability;
  }
  health.cache_copies =
      static_cast<std::uint32_t>(stripe.caches.size());
  health.durability_gap =
      health.current_durability >= health.required_durability
          ? 0
          : health.required_durability - health.current_durability;
  health.degraded = health.missing_shards != 0 ||
                    health.current_durability < health.required_durability;
  return health;
}

PoolHealth PoolEngine::pool_health() const {
  PoolHealth health;
  health.total_stripes = impl_->stripes.size();
  for (const auto& entry : impl_->devices) {
    health.total_capacity += entry.second.cfg.capacity_bytes;
    health.used_bytes += entry.second.used_bytes;
  }
  std::vector<Id> ids;
  ids.reserve(impl_->stripes.size());
  for (const auto& entry : impl_->stripes) {
    ids.push_back(entry.first);
  }
  std::sort(ids.begin(), ids.end());
  for (Id stripe_id : ids) {
    const StripeRec& stripe = impl_->stripes.at(stripe_id);
    health.cache_only_copies += stripe.caches.size();
    StripeHealth single = stripe_health(stripe_id);
    if (single.degraded) {
      ++health.degraded_stripes;
      health.degraded_stripe_ids.push_back(stripe_id);
    } else {
      ++health.healthy_stripes;
    }
  }
  return health;
}

}  // namespace mdpool
