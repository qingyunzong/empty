#pragma once

#include <cstdint>
#include <limits>

namespace smq {

using BlockId = uint64_t;
using RegionId = uint64_t;

constexpr std::size_t kQueueLevels = 64;
constexpr uint32_t kInvalidSlot = std::numeric_limits<uint32_t>::max();
constexpr BlockId kInvalidBlock = std::numeric_limits<BlockId>::max();

enum class IoType : uint8_t {
    Read,
    Write
};

enum class CacheMode : uint8_t {
    WriteBack,
    WriteThrough
};

enum class BlockState : uint8_t {
    Clean,
    Dirty,
    Migrating
};

enum class DecisionType : uint8_t {
    Hit,
    Promote,
    Demote,
    Writeback,
    Passthrough,
    Wait
};

struct SmqConfig {
    uint32_t cache_blocks = 512;
    uint32_t hotspot_slots = 0;
    uint32_t region_blocks = 64;
    uint32_t aging_period_accesses = 512;
    uint32_t decay_percent = 50;
    uint32_t score_quantum = 128;
    uint32_t access_score = 256;
    uint32_t promotion_level = 12;
    uint32_t promotion_min_region_hits = 64;
    uint32_t promotion_budget_per_epoch = 128;
    uint32_t scan_threshold = 64;
    uint32_t scan_cooldown_epochs = 2;
    uint32_t scan_cooldown_accesses = 128;
    uint32_t jitter_range = 128;
    double dirty_high_watermark = 0.75;
    double dirty_low_watermark = 0.50;
    uint32_t writeback_batch = 16;
    uint64_t rng_seed = 0x534d514d51554555ULL;
    bool scan_bypass_enabled = true;
    CacheMode cache_mode = CacheMode::WriteBack;
};

struct AccessPlan {
    DecisionType type = DecisionType::Passthrough;
    BlockId block = 0;
    uint32_t slot = kInvalidSlot;
    BlockId victim = kInvalidBlock;
    bool victim_dirty = false;
    bool scan_detected = false;
    bool intended_dirty = false;
    uint8_t priority_level = 0;
};

struct PolicyStats {
    std::size_t cache_entries = 0;
    std::size_t clean_entries = 0;
    std::size_t dirty_entries = 0;
    std::size_t migrating_entries = 0;
    std::size_t hotspot_entries = 0;
    std::size_t hotspot_capacity = 0;
    uint64_t accesses = 0;
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t promotions = 0;
    uint64_t demotions = 0;
    uint64_t writebacks = 0;
    uint64_t scan_bypasses = 0;
    uint64_t aging_epochs = 0;
    uint64_t promotion_budget_used = 0;
    double dirty_ratio = 0.0;
};

} // namespace smq
