#include "smq/policy.hpp"

#include <stdexcept>
#include <utility>

namespace smq {

bool SequentialScanner::observe(BlockId block) {
    if (!has_last_) {
        has_last_ = true;
        last_block_ = block;
        run_ = 1;
        return run_ >= threshold_;
    }

    const bool adjacent = block > last_block_ ? (block - last_block_ == 1U)
                                              : (last_block_ - block == 1U);
    if (adjacent) {
        ++run_;
    } else {
        run_ = 1;
    }
    last_block_ = block;
    return run_ >= threshold_;
}

void SequentialScanner::reset() {
    run_ = 0;
    last_block_ = 0;
    has_last_ = false;
}

SmqPolicy::SmqPolicy(SmqConfig config)
    : config_(config),
      hotspot_capacity_(0),
      rng_(config.rng_seed),
      scanner_(config.scan_threshold) {
    validate_config();
    hotspot_capacity_ = config_.hotspot_slots == 0 ? config_.cache_blocks * 2U : config_.hotspot_slots;
    for (uint32_t slot = config_.cache_blocks; slot > 0; --slot) {
        free_slots_.push_back(slot - 1U);
    }
}

void SmqPolicy::validate_config() const {
    if (config_.cache_blocks == 0 || config_.cache_blocks > 1'000'000U) {
        throw std::invalid_argument("cache_blocks must be in [1, 1000000]");
    }
    if (config_.hotspot_slots > 10'000'000U) {
        throw std::invalid_argument("hotspot_slots is too large");
    }
    if (config_.region_blocks == 0) {
        throw std::invalid_argument("region_blocks must be nonzero");
    }
    if (config_.decay_percent == 0 || config_.decay_percent >= 100U) {
        throw std::invalid_argument("decay_percent must be in [1, 99]");
    }
    if (config_.score_quantum == 0 || config_.access_score == 0) {
        throw std::invalid_argument("score quantization and access score must be nonzero");
    }
    if (config_.promotion_level >= kQueueLevels || config_.scan_threshold == 0 ||
        config_.writeback_batch == 0) {
        throw std::invalid_argument("queue, scan, and writeback configuration is invalid");
    }
    if (!(config_.dirty_low_watermark > 0.0 && config_.dirty_low_watermark < 1.0 &&
          config_.dirty_high_watermark > config_.dirty_low_watermark &&
          config_.dirty_high_watermark < 1.0)) {
        throw std::invalid_argument("dirty watermarks must satisfy 0 < low < high < 1");
    }
}

uint8_t SmqPolicy::map_score(uint64_t score, int64_t jitter) const {
    int64_t adjusted = static_cast<int64_t>(score) + jitter;
    if (adjusted < 0) {
        adjusted = 0;
    }
    const uint64_t scaled = static_cast<uint64_t>(adjusted) / config_.score_quantum;
    if (scaled >= kQueueLevels) {
        return static_cast<uint8_t>(kQueueLevels - 1U);
    }
    return static_cast<uint8_t>(scaled);
}

void SmqPolicy::note_access() {
    ++total_accesses_;
    if (config_.aging_period_accesses != 0 &&
        total_accesses_ % static_cast<uint64_t>(config_.aging_period_accesses) == 0) {
        age();
    }
}

void SmqPolicy::erase_cache_queue(CacheEntry &entry) {
    if (!entry.queued) {
        return;
    }
    auto &queues = entry.dirty ? dirty_queues_ : clean_queues_;
    auto &queue = queues[entry.level];
    queue.erase(entry.queue_node);
    entry.queued = false;
}

void SmqPolicy::enqueue_cache(CacheEntry &entry) {
    auto &queues = entry.dirty ? dirty_queues_ : clean_queues_;
    auto &queue = queues[entry.level];
    entry.queue_node = queue.insert(queue.end(), entry.block);
    entry.queued = true;
}

void SmqPolicy::requeue_cache(CacheEntry &entry) {
    erase_cache_queue(entry);
    entry.level = map_score(entry.score, rng_.symmetric_bias(static_cast<int64_t>(config_.jitter_range)));
    enqueue_cache(entry);
}

void SmqPolicy::touch_cache(CacheEntry &entry, IoType type, bool scan_detected) {
    ++entry.accesses;
    entry.last_epoch = epoch_;
    entry.score += config_.access_score;

    if (type == IoType::Write && config_.cache_mode == CacheMode::WriteBack) {
        if (!entry.dirty) {
            erase_cache_queue(entry);
            entry.dirty = true;
            entry.state = BlockState::Dirty;
        }
    }

    if (scan_detected && type == IoType::Read) {
        return;
    }
    requeue_cache(entry);
}

void SmqPolicy::erase_hotspot_queue(HotspotEntry &entry) {
    if (!entry.queued) {
        return;
    }
    hotspot_queues_[entry.level].erase(entry.queue_node);
    entry.queued = false;
}

void SmqPolicy::enqueue_hotspot(HotspotEntry &entry) {
    auto &queue = hotspot_queues_[entry.level];
    entry.queue_node = queue.insert(queue.end(), entry.region);
    entry.queued = true;
}

void SmqPolicy::requeue_hotspot(HotspotEntry &entry) {
    erase_hotspot_queue(entry);
    entry.level = map_score(entry.score, rng_.symmetric_bias(static_cast<int64_t>(config_.jitter_range)));
    enqueue_hotspot(entry);
}

uint32_t SmqPolicy::allocate_slot() {
    if (free_slots_.empty()) {
        throw std::runtime_error("SMQ cache has no free slot");
    }
    const uint32_t slot = free_slots_.back();
    free_slots_.pop_back();
    return slot;
}

void SmqPolicy::release_slot(uint32_t slot) {
    free_slots_.push_back(slot);
}

void SmqPolicy::record_hotspot(BlockId block, bool scan_detected) {
    const RegionId region = block / static_cast<BlockId>(config_.region_blocks);
    auto it = hotspot_.find(region);
    if (it == hotspot_.end()) {
        if (hotspot_.size() >= hotspot_capacity_) {
            evict_hotspot_victim();
        }

        HotspotEntry entry;
        entry.region = region;
        entry.slot = static_cast<uint32_t>(hotspot_.size());
        entry.score = config_.access_score;
        entry.hits = 1;
        entry.last_epoch = epoch_;
        entry.level = map_score(entry.score, rng_.symmetric_bias(static_cast<int64_t>(config_.jitter_range)));
        if (scan_detected) {
            entry.scan_blocked_until =
                total_accesses_ + static_cast<uint64_t>(config_.scan_cooldown_accesses);
        }
        auto inserted = hotspot_.emplace(region, std::move(entry));
        enqueue_hotspot(inserted.first->second);
        return;
    }

    HotspotEntry &entry = it->second;
    ++entry.hits;
    entry.score += config_.access_score;
    entry.last_epoch = epoch_;
    if (scan_detected) {
        entry.scan_blocked_until =
            total_accesses_ + static_cast<uint64_t>(config_.scan_cooldown_accesses);
    }
    requeue_hotspot(entry);
}

void SmqPolicy::evict_hotspot_victim() {
    for (uint8_t level = 0; level < kQueueLevels; ++level) {
        auto &queue = hotspot_queues_[level];
        if (queue.empty()) {
            continue;
        }
        const RegionId region = queue.front();
        auto it = hotspot_.find(region);
        if (it != hotspot_.end()) {
            erase_hotspot_queue(it->second);
            hotspot_.erase(it);
        }
        return;
    }
}

bool SmqPolicy::promotion_allowed(const HotspotEntry &entry) const {
    if (entry.hits < config_.promotion_min_region_hits) {
        return false;
    }
    if (entry.level < config_.promotion_level) {
        return false;
    }
    if (entry.scan_blocked_until > total_accesses_) {
        return false;
    }
    if (config_.promotion_budget_per_epoch != 0 &&
        promotions_this_epoch_ >= config_.promotion_budget_per_epoch) {
        return false;
    }
    return true;
}

BlockId SmqPolicy::select_victim() const {
    BlockId clean_victim = kInvalidBlock;
    uint8_t clean_level = 0;
    BlockId dirty_victim = kInvalidBlock;
    uint8_t dirty_level = 0;

    for (uint8_t level = 0; level < kQueueLevels; ++level) {
        if (clean_victim == kInvalidBlock && !clean_queues_[level].empty()) {
            clean_victim = clean_queues_[level].front();
            clean_level = level;
        }
        if (dirty_victim == kInvalidBlock && !dirty_queues_[level].empty()) {
            dirty_victim = dirty_queues_[level].front();
            dirty_level = level;
        }
    }

    if (clean_victim == kInvalidBlock) {
        return dirty_victim;
    }
    if (dirty_victim == kInvalidBlock) {
        return clean_victim;
    }
    if (clean_level <= dirty_level) {
        return clean_victim;
    }
    return dirty_victim;
}

CacheEntry &SmqPolicy::must_cache_entry(BlockId block) {
    auto it = cache_.find(block);
    if (it == cache_.end()) {
        throw std::out_of_range("SMQ cache block is missing");
    }
    return it->second;
}

AccessPlan SmqPolicy::plan_access(BlockId block, IoType type) {
    AccessPlan plan;
    plan.block = block;
    note_access();

    const bool scan_detected = config_.scan_bypass_enabled && scanner_.observe(block);
    plan.scan_detected = scan_detected;

    auto cached = cache_.find(block);
    if (cached != cache_.end()) {
        CacheEntry &entry = cached->second;
        if (entry.state == BlockState::Migrating) {
            plan.type = DecisionType::Wait;
            return plan;
        }
        ++hits_;
        touch_cache(entry, type, scan_detected);
        plan.type = DecisionType::Hit;
        plan.slot = entry.slot;
        plan.priority_level = entry.level;
        plan.intended_dirty = entry.dirty;
        return plan;
    }

    ++misses_;
    record_hotspot(block, scan_detected);

    if (scan_detected) {
        ++scan_bypasses_;
        plan.type = DecisionType::Passthrough;
        return plan;
    }

    const RegionId region = block / static_cast<BlockId>(config_.region_blocks);
    auto hotspot = hotspot_.find(region);
    if (hotspot == hotspot_.end() || !promotion_allowed(hotspot->second)) {
        plan.type = DecisionType::Passthrough;
        return plan;
    }

    if (!free_slots_.empty()) {
        return begin_promotion(block, type);
    }

    const BlockId victim = select_victim();
    if (victim == kInvalidBlock) {
        plan.type = DecisionType::Wait;
        return plan;
    }

    CacheEntry &victim_entry = must_cache_entry(victim);
    plan.victim = victim;
    plan.victim_dirty = victim_entry.dirty;
    erase_cache_queue(victim_entry);
    victim_entry.state = BlockState::Migrating;
    plan.type = victim_entry.dirty ? DecisionType::Writeback : DecisionType::Demote;
    return plan;
}

AccessPlan SmqPolicy::begin_promotion(BlockId block, IoType type) {
    AccessPlan plan;
    plan.block = block;
    plan.type = DecisionType::Promote;
    plan.intended_dirty = type == IoType::Write && config_.cache_mode == CacheMode::WriteBack;

    uint64_t score = config_.access_score;
    uint8_t initial_level = 0;
    const RegionId region = block / static_cast<BlockId>(config_.region_blocks);
    auto hotspot = hotspot_.find(region);
    if (hotspot != hotspot_.end()) {
        score = hotspot->second.score;
        initial_level = hotspot->second.level;
    }

    const uint32_t slot = allocate_slot();
    CacheEntry entry;
    entry.block = block;
    entry.slot = slot;
    entry.score = score;
    entry.level = initial_level;
    entry.accesses = 1;
    entry.last_epoch = epoch_;
    entry.state = BlockState::Migrating;

    auto inserted = cache_.emplace(block, std::move(entry));
    if (!inserted.second) {
        release_slot(slot);
        throw std::runtime_error("promotion block already exists");
    }

    CacheEntry &created = inserted.first->second;
    created.level = map_score(created.score,
                              rng_.symmetric_bias(static_cast<int64_t>(config_.jitter_range)));
    ++promotions_;
    ++promotions_this_epoch_;
    plan.slot = slot;
    plan.priority_level = created.level;
    return plan;
}

void SmqPolicy::complete_promotion(BlockId block, bool dirty) {
    CacheEntry &entry = must_cache_entry(block);
    if (entry.state != BlockState::Migrating) {
        throw std::logic_error("cannot complete promotion for non-migrating block");
    }
    entry.state = dirty ? BlockState::Dirty : BlockState::Clean;
    entry.dirty = dirty;
    entry.level = map_score(entry.score,
                            rng_.symmetric_bias(static_cast<int64_t>(config_.jitter_range)));
    enqueue_cache(entry);
}

bool SmqPolicy::begin_writeback(BlockId block) {
    CacheEntry &entry = must_cache_entry(block);
    if (entry.state == BlockState::Migrating) {
        return false;
    }
    erase_cache_queue(entry);
    entry.state = BlockState::Migrating;
    return true;
}

void SmqPolicy::complete_writeback_retain(BlockId block) {
    CacheEntry &entry = must_cache_entry(block);
    if (entry.state != BlockState::Migrating) {
        throw std::logic_error("cannot complete writeback for non-migrating block");
    }
    entry.state = BlockState::Clean;
    entry.dirty = false;
    enqueue_cache(entry);
    ++writebacks_;
}

void SmqPolicy::complete_writeback_evict(BlockId block) {
    auto it = cache_.find(block);
    if (it == cache_.end()) {
        throw std::out_of_range("writeback victim is missing");
    }
    erase_cache_queue(it->second);
    release_slot(it->second.slot);
    cache_.erase(it);
    ++writebacks_;
    ++demotions_;
}

void SmqPolicy::complete_eviction(BlockId block) {
    auto it = cache_.find(block);
    if (it == cache_.end()) {
        throw std::out_of_range("eviction victim is missing");
    }
    erase_cache_queue(it->second);
    release_slot(it->second.slot);
    cache_.erase(it);
    ++demotions_;
}

std::vector<BlockId> SmqPolicy::select_writeback_candidates(uint32_t max_count) const {
    std::vector<BlockId> candidates;
    if (max_count == 0) {
        return candidates;
    }
    candidates.reserve(max_count);
    for (uint8_t level = 0; level < kQueueLevels && candidates.size() < max_count; ++level) {
        for (const BlockId block : dirty_queues_[level]) {
            candidates.push_back(block);
            if (candidates.size() == max_count) {
                break;
            }
        }
    }
    return candidates;
}

bool SmqPolicy::dirty_high_watermark_reached() const {
    return dirty_ratio() >= config_.dirty_high_watermark;
}

double SmqPolicy::dirty_ratio() const {
    if (config_.cache_blocks == 0) {
        return 0.0;
    }
    return static_cast<double>(dirty_count()) / static_cast<double>(config_.cache_blocks);
}

bool SmqPolicy::is_cached(BlockId block) const {
    return cache_.find(block) != cache_.end();
}

BlockState SmqPolicy::state(BlockId block) const {
    auto it = cache_.find(block);
    return it == cache_.end() ? BlockState::Clean : it->second.state;
}

bool SmqPolicy::find_state(BlockId block, BlockState &state, uint32_t &slot) const {
    auto it = cache_.find(block);
    if (it == cache_.end()) {
        return false;
    }
    state = it->second.state;
    slot = it->second.slot;
    return true;
}

uint8_t SmqPolicy::priority_level(BlockId block) const {
    auto it = cache_.find(block);
    if (it == cache_.end()) {
        throw std::out_of_range("SMQ cache block is missing");
    }
    return it->second.level;
}

uint32_t SmqPolicy::slot_of(BlockId block) const {
    auto it = cache_.find(block);
    if (it == cache_.end()) {
        throw std::out_of_range("SMQ cache block is missing");
    }
    return it->second.slot;
}

bool SmqPolicy::is_dirty(BlockId block) const {
    auto it = cache_.find(block);
    if (it == cache_.end()) {
        throw std::out_of_range("SMQ cache block is missing");
    }
    return it->second.dirty;
}

std::size_t SmqPolicy::dirty_count() const {
    std::size_t count = 0;
    for (const auto &[block, entry] : cache_) {
        (void)block;
        if (entry.dirty) {
            ++count;
        }
    }
    return count;
}

std::size_t SmqPolicy::migrating_count() const {
    std::size_t count = 0;
    for (const auto &[block, entry] : cache_) {
        (void)block;
        if (entry.state == BlockState::Migrating) {
            ++count;
        }
    }
    return count;
}

PolicyStats SmqPolicy::stats() const {
    PolicyStats result;
    result.cache_entries = cache_.size();
    result.hotspot_entries = hotspot_.size();
    result.hotspot_capacity = hotspot_capacity_;
    result.accesses = total_accesses_;
    result.hits = hits_;
    result.misses = misses_;
    result.promotions = promotions_;
    result.demotions = demotions_;
    result.writebacks = writebacks_;
    result.scan_bypasses = scan_bypasses_;
    result.aging_epochs = epoch_;
    result.promotion_budget_used = promotions_this_epoch_;
    result.dirty_ratio = dirty_ratio();
    for (const auto &[block, entry] : cache_) {
        (void)block;
        if (entry.state == BlockState::Migrating) {
            ++result.migrating_entries;
        }
        if (entry.dirty) {
            ++result.dirty_entries;
        } else if (entry.state == BlockState::Clean) {
            ++result.clean_entries;
        }
    }
    return result;
}

void SmqPolicy::age_hotspots() {
    for (auto &[region, entry] : hotspot_) {
        (void)region;
        entry.score = entry.score * static_cast<uint64_t>(config_.decay_percent) / 100ULL;
        requeue_hotspot(entry);
    }
}

void SmqPolicy::age_cache() {
    for (auto &[block, entry] : cache_) {
        (void)block;
        entry.score = entry.score * static_cast<uint64_t>(config_.decay_percent) / 100ULL;
        if (entry.state == BlockState::Migrating) {
            entry.level = map_score(entry.score,
                                    rng_.symmetric_bias(static_cast<int64_t>(config_.jitter_range)));
        } else {
            requeue_cache(entry);
        }
    }
}

void SmqPolicy::age() {
    ++epoch_;
    promotions_this_epoch_ = 0;
    age_cache();
    age_hotspots();
}

MetadataImage SmqPolicy::export_metadata(uint64_t sequence, uint32_t block_size,
                                         uint64_t device_blocks) const {
    MetadataImage image;
    image.block_size = block_size;
    image.cache_blocks = config_.cache_blocks;
    image.device_blocks = device_blocks;
    image.sequence = sequence;
    image.entries.reserve(cache_.size());
    for (const auto &[block, entry] : cache_) {
        MetadataEntry record;
        record.slot = entry.slot;
        record.block = block;
        record.flags = kMetadataValid;
        if (entry.dirty) {
            record.flags |= kMetadataDirty;
        }
        if (entry.state == BlockState::Migrating) {
            record.flags |= kMetadataMigrating;
        }
        record.priority_level = entry.level;
        image.entries.push_back(record);
    }
    return image;
}

void SmqPolicy::restore_cache_entry(const MetadataEntry &entry, std::vector<bool> &occupied) {
    const bool dirty = (entry.flags & kMetadataDirty) != 0;
    const bool migrating = (entry.flags & kMetadataMigrating) != 0;
    if (migrating && !dirty) {
        return;
    }

    CacheEntry restored;
    restored.block = entry.block;
    restored.slot = entry.slot;
    restored.level = entry.priority_level;
    restored.score = static_cast<uint64_t>(entry.priority_level) * config_.score_quantum;
    restored.last_epoch = epoch_;
    restored.dirty = dirty;
    restored.state = dirty ? BlockState::Dirty : BlockState::Clean;

    auto inserted = cache_.emplace(entry.block, std::move(restored));
    if (!inserted.second) {
        throw MetadataError("duplicate block in restored metadata");
    }
    occupied[entry.slot] = true;
    enqueue_cache(inserted.first->second);
}

void SmqPolicy::restore_metadata(const MetadataImage &image) {
    for (auto &queue : clean_queues_) {
        queue.clear();
    }
    for (auto &queue : dirty_queues_) {
        queue.clear();
    }
    for (auto &queue : hotspot_queues_) {
        queue.clear();
    }
    cache_.clear();
    hotspot_.clear();
    free_slots_.clear();

    std::vector<bool> occupied(config_.cache_blocks, false);
    for (const MetadataEntry &entry : image.entries) {
        restore_cache_entry(entry, occupied);
    }
    for (uint32_t slot = config_.cache_blocks; slot > 0; --slot) {
        if (!occupied[slot - 1U]) {
            free_slots_.push_back(slot - 1U);
        }
    }
}

bool SmqPolicy::simulate_read(BlockId block) {
    AccessPlan plan = plan_access(block, IoType::Read);
    switch (plan.type) {
    case DecisionType::Hit:
        return true;
    case DecisionType::Promote:
        complete_promotion(plan.block, false);
        return false;
    case DecisionType::Demote:
        complete_eviction(plan.victim);
        complete_promotion(begin_promotion(block, IoType::Read).block, false);
        return false;
    case DecisionType::Writeback:
        complete_writeback_evict(plan.victim);
        complete_promotion(begin_promotion(block, IoType::Read).block, false);
        return false;
    case DecisionType::Passthrough:
    case DecisionType::Wait:
    default:
        return false;
    }
}

} // namespace smq
