#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gsb::slab {

constexpr uint32_t ITEM_ACTIVE = 0x00000001U;
constexpr int64_t NO_TTL_MS = -1;

enum class Generation : uint8_t {
    Hot = 0,
    Warm = 1,
    Cold = 2,
    Temp = 3,
};

enum class PutStatus : uint8_t {
    Ok = 0,
    InvalidKey = 1,
    ValueTooLarge = 2,
    OutOfPages = 3,
};

struct RebalanceConfig {
    bool enabled = true;
    size_t max_pages_per_cycle = 1;
    size_t hungry_eviction_threshold = 1;
    int64_t stale_page_age_ms = 1000;
    int64_t stale_item_age_ms = 1000;
    double expired_page_ratio = 0.50;
    double stale_page_ratio = 0.50;
    double reclaimable_page_ratio = 0.80;
    int64_t cooldown_ms = 0;
};

struct CacheConfig {
    size_t page_size = static_cast<size_t>(1024) * 1024;  // 1 MiB
    size_t min_slot_size = 64;
    size_t growth_numerator = 5;
    size_t growth_denominator = 4;
    size_t max_pages = 64;
    double hot_ratio = 0.20;
    double warm_ratio = 0.40;
    int64_t temp_ttl_threshold_ms = 60000;
    RebalanceConfig rebalance{};
    std::function<int64_t()> clock;
    bool start_background = false;
    int64_t background_interval_ms = 1000;
};

struct ClassStats {
    size_t id = 0;
    size_t slot_size = 0;
    size_t slots_per_page = 0;
    size_t pages = 0;
    size_t total_slots = 0;
    size_t used_slots = 0;
    size_t hot_items = 0;
    size_t warm_items = 0;
    size_t cold_items = 0;
    size_t temp_items = 0;
    size_t hot_quota = 0;
    size_t warm_quota = 0;
    std::vector<uint64_t> page_ids;
    uint64_t hits = 0;
    uint64_t expired_evictions = 0;
    uint64_t nonexpired_evictions = 0;
    uint64_t hot_to_warm_promotions = 0;
    uint64_t hot_to_cold_demotions = 0;
    uint64_t cold_to_warm_rescues = 0;
    uint64_t warm_to_cold_demotions = 0;
    uint64_t page_rebalance_removals = 0;
    uint64_t pinned_readers_detached = 0;
    uint64_t nonexpired_evictions_since_rebalance = 0;
    int64_t last_nonexpired_eviction_ms = -1;
};

struct CacheStats {
    size_t total_items = 0;
    size_t allocated_pages = 0;
    size_t free_pages = 0;
    uint64_t total_hits = 0;
    uint64_t total_misses = 0;
    uint64_t rebalance_cycles = 0;
    uint64_t migrated_pages = 0;
    std::vector<ClassStats> classes;
};

struct ItemInfo {
    std::string key;
    Generation generation = Generation::Hot;
    uint32_t flags = 0;
    uint64_t hits = 0;
    int64_t created_at_ms = 0;
    int64_t last_access_ms = 0;
    int64_t expires_at_ms = NO_TTL_MS;
    size_t class_id = 0;
    uint64_t page_id = 0;
    size_t slot_index = 0;
    int reader_refs = 0;
};

struct PageMigrationRecord {
    uint64_t page_id = 0;
    size_t from_class = 0;
    size_t to_class = 0;
    size_t scanned_slots = 0;
    size_t expired_items = 0;
    size_t low_heat_items = 0;
    size_t pinned_reader_items = 0;
    double donor_expired_ratio = 0.0;
    double donor_stale_ratio = 0.0;
};

struct RebalanceReport {
    int64_t now_ms = 0;
    size_t cycles = 0;
    std::vector<PageMigrationRecord> migrations;
    bool has_migration() const noexcept { return !migrations.empty(); }
};

class ItemRef {
public:
    ItemRef() noexcept = default;
    explicit ItemRef(struct Item* item) noexcept;
    ~ItemRef();
    ItemRef(const ItemRef& other) noexcept;
    ItemRef& operator=(const ItemRef& other) noexcept;
    ItemRef(ItemRef&& other) noexcept;
    ItemRef& operator=(ItemRef&& other) noexcept;

    void reset() noexcept;
    struct Item* get() const noexcept;
    explicit operator bool() const noexcept;

    const std::string& key() const;
    std::vector<uint8_t> value() const;
    size_t value_size() const;
    int64_t expires_at_ms() const;
    uint32_t flags() const;
    uint64_t hit_count() const;
    int ref_count() const;

private:
    struct Item* item_ = nullptr;
};

class SlabCache {
public:
    explicit SlabCache(CacheConfig config = {});
    ~SlabCache();

    SlabCache(const SlabCache&) = delete;
    SlabCache& operator=(const SlabCache&) = delete;
    SlabCache(SlabCache&&) = delete;
    SlabCache& operator=(SlabCache&&) = delete;

    PutStatus put(const std::string& key,
                  const std::vector<uint8_t>& value,
                  int64_t ttl_ms = NO_TTL_MS);
    PutStatus put_bytes(const std::string& key,
                        const void* data,
                        size_t size,
                        int64_t ttl_ms = NO_TTL_MS);
    ItemRef get(const std::string& key);
    bool erase(const std::string& key);

    std::optional<ItemInfo> inspect(const std::string& key) const;
    CacheStats stats() const;
    size_t class_id_for_size(size_t required_bytes) const;
    int64_t now_ms() const;
    const CacheConfig& config() const noexcept;

    RebalanceReport rebalance_once();
    void start_background(int64_t interval_ms);
    void stop_background() noexcept;
    bool background_running() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

const char* generation_name(Generation generation) noexcept;
const char* put_status_name(PutStatus status) noexcept;

}  // namespace gsb::slab
