#pragma once

#include <array>
#include <cstdint>
#include <list>
#include <map>
#include <vector>

#include "smq/metadata.hpp"
#include "smq/rng.hpp"
#include "smq/types.hpp"

namespace smq {

class SequentialScanner {
public:
    explicit SequentialScanner(uint32_t threshold = 64) : threshold_(threshold == 0 ? 1 : threshold) {}

    bool observe(BlockId block);
    void reset();

    uint32_t run_length() const { return run_; }
    uint32_t threshold() const { return threshold_; }

private:
    uint32_t threshold_;
    uint32_t run_ = 0;
    BlockId last_block_ = 0;
    bool has_last_ = false;
};

struct CacheEntry {
    BlockId block = 0;
    uint32_t slot = kInvalidSlot;
    uint8_t level = 0;
    uint64_t score = 0;
    uint64_t accesses = 0;
    uint64_t last_epoch = 0;
    bool dirty = false;
    BlockState state = BlockState::Clean;
    bool queued = false;
    std::list<BlockId>::iterator queue_node;
};

struct HotspotEntry {
    RegionId region = 0;
    uint32_t slot = kInvalidSlot;
    uint8_t level = 0;
    uint64_t score = 0;
    uint64_t hits = 0;
    uint64_t last_epoch = 0;
    uint64_t scan_blocked_until = 0;
    bool queued = false;
    std::list<RegionId>::iterator queue_node;
};

class SmqPolicy {
public:
    explicit SmqPolicy(SmqConfig config = SmqConfig{});

    const SmqConfig &config() const { return config_; }
    uint64_t epoch() const { return epoch_; }
    uint32_t hotspot_capacity() const { return hotspot_capacity_; }
    std::size_t free_slot_count() const { return free_slots_.size(); }

    AccessPlan plan_access(BlockId block, IoType type);
    AccessPlan begin_promotion(BlockId block, IoType type);

    void complete_promotion(BlockId block, bool dirty);
    bool begin_writeback(BlockId block);
    void complete_writeback_retain(BlockId block);
    void complete_writeback_evict(BlockId block);
    void complete_eviction(BlockId block);

    std::vector<BlockId> select_writeback_candidates(uint32_t max_count) const;
    bool dirty_high_watermark_reached() const;
    double dirty_ratio() const;

    bool is_cached(BlockId block) const;
    BlockState state(BlockId block) const;
    bool find_state(BlockId block, BlockState &state, uint32_t &slot) const;
    uint8_t priority_level(BlockId block) const;
    uint32_t slot_of(BlockId block) const;
    bool is_dirty(BlockId block) const;

    std::size_t cache_size() const { return cache_.size(); }
    std::size_t dirty_count() const;
    std::size_t migrating_count() const;
    std::size_t hotspot_size() const { return hotspot_.size(); }
    const std::array<std::list<BlockId>, kQueueLevels> &clean_queues() const { return clean_queues_; }
    const std::array<std::list<BlockId>, kQueueLevels> &dirty_queues() const { return dirty_queues_; }
    const std::array<std::list<RegionId>, kQueueLevels> &hotspot_queues() const { return hotspot_queues_; }

    PolicyStats stats() const;
    void age();

    MetadataImage export_metadata(uint64_t sequence, uint32_t block_size, uint64_t device_blocks) const;
    void restore_metadata(const MetadataImage &image);

    bool simulate_read(BlockId block);

private:
    uint8_t map_score(uint64_t score, int64_t jitter) const;
    void validate_config() const;
    void note_access();
    void record_hotspot(BlockId block, bool scan_detected);
    void evict_hotspot_victim();
    bool promotion_allowed(const HotspotEntry &entry) const;
    BlockId select_victim() const;
    CacheEntry &must_cache_entry(BlockId block);
    void erase_cache_queue(CacheEntry &entry);
    void enqueue_cache(CacheEntry &entry);
    void requeue_cache(CacheEntry &entry);
    void touch_cache(CacheEntry &entry, IoType type, bool scan_detected);
    void erase_hotspot_queue(HotspotEntry &entry);
    void enqueue_hotspot(HotspotEntry &entry);
    void requeue_hotspot(HotspotEntry &entry);
    uint32_t allocate_slot();
    void release_slot(uint32_t slot);
    void age_hotspots();
    void age_cache();
    void restore_cache_entry(const MetadataEntry &entry, std::vector<bool> &occupied);

    SmqConfig config_;
    uint32_t hotspot_capacity_;
    DeterministicRng rng_;
    SequentialScanner scanner_;

    std::array<std::list<BlockId>, kQueueLevels> clean_queues_;
    std::array<std::list<BlockId>, kQueueLevels> dirty_queues_;
    std::array<std::list<RegionId>, kQueueLevels> hotspot_queues_;

    std::map<BlockId, CacheEntry> cache_;
    std::map<RegionId, HotspotEntry> hotspot_;
    std::vector<uint32_t> free_slots_;

    uint64_t total_accesses_ = 0;
    uint64_t epoch_ = 0;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
    uint64_t promotions_ = 0;
    uint64_t demotions_ = 0;
    uint64_t writebacks_ = 0;
    uint64_t scan_bypasses_ = 0;
    uint64_t promotions_this_epoch_ = 0;
};

} // namespace smq
