#include "gsb/generational_slab_cache.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gsb::slab {

namespace {

constexpr size_t kInvalidClass = std::numeric_limits<size_t>::max();
constexpr size_t kUnassignedPageClass = std::numeric_limits<size_t>::max();

int64_t default_clock_ms() {
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

size_t geometric_next_size(size_t value, size_t numerator, size_t denominator) {
    size_t product = 0;
    if (__builtin_mul_overflow(value, numerator, &product)) {
        throw std::invalid_argument("size class growth arithmetic overflow");
    }
    const size_t rounding = denominator - 1U;
    size_t rounded = 0;
    if (__builtin_add_overflow(product, rounding, &rounded)) {
        throw std::invalid_argument("size class growth arithmetic overflow");
    }
    return rounded / denominator;
}

double ratio_of(size_t part, size_t whole) noexcept {
    if (whole == 0) {
        return 0.0;
    }
    return static_cast<double>(part) / static_cast<double>(whole);
}

}  // namespace

struct Item {
    std::string key;
    std::vector<uint8_t> value;
    std::atomic<int> ref_count{1};

    int64_t created_at_ms = 0;
    int64_t last_access_ms = 0;
    int64_t expires_at_ms = NO_TTL_MS;
    std::atomic<uint64_t> hits{0};
    std::atomic<uint32_t> flags{0};

    Generation generation = Generation::Hot;
    Item* prev = nullptr;
    Item* next = nullptr;

    size_t class_id = 0;
    uint64_t page_id = 0;
    size_t slot_index = 0;
    void* owner_page = nullptr;

    void retain() noexcept {
        ref_count.fetch_add(1, std::memory_order_relaxed);
    }

    void release() noexcept {
        if (ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }

    int reader_reference_count() const noexcept {
        return ref_count.load(std::memory_order_acquire);
    }
};

ItemRef::ItemRef(Item* item) noexcept : item_(item) {
    if (item_ != nullptr) {
        item_->retain();
    }
}

ItemRef::~ItemRef() {
    reset();
}

ItemRef::ItemRef(const ItemRef& other) noexcept : item_(other.item_) {
    if (item_ != nullptr) {
        item_->retain();
    }
}

ItemRef& ItemRef::operator=(const ItemRef& other) noexcept {
    if (this != &other) {
        reset();
        item_ = other.item_;
        if (item_ != nullptr) {
            item_->retain();
        }
    }
    return *this;
}

ItemRef::ItemRef(ItemRef&& other) noexcept : item_(other.item_) {
    other.item_ = nullptr;
}

ItemRef& ItemRef::operator=(ItemRef&& other) noexcept {
    if (this != &other) {
        reset();
        item_ = other.item_;
        other.item_ = nullptr;
    }
    return *this;
}

void ItemRef::reset() noexcept {
    if (item_ != nullptr) {
        item_->release();
        item_ = nullptr;
    }
}

Item* ItemRef::get() const noexcept {
    return item_;
}

ItemRef::operator bool() const noexcept {
    return item_ != nullptr;
}

const std::string& ItemRef::key() const {
    return item_->key;
}

std::vector<uint8_t> ItemRef::value() const {
    return item_->value;
}

size_t ItemRef::value_size() const {
    return item_->value.size();
}

int64_t ItemRef::expires_at_ms() const {
    return item_->expires_at_ms;
}

uint32_t ItemRef::flags() const {
    return item_->flags.load(std::memory_order_acquire);
}

uint64_t ItemRef::hit_count() const {
    return item_->hits.load(std::memory_order_acquire);
}

int ItemRef::ref_count() const {
    return item_->reader_reference_count();
}

namespace {

class LruList {
public:
    Item* head = nullptr;
    Item* tail = nullptr;
    size_t size = 0;

    bool empty() const noexcept {
        return size == 0;
    }

    void push_front(Item* item) noexcept {
        item->prev = nullptr;
        item->next = head;
        if (head != nullptr) {
            head->prev = item;
        } else {
            tail = item;
        }
        head = item;
        ++size;
    }

    void remove(Item* item) noexcept {
        if (item->prev != nullptr) {
            item->prev->next = item->next;
        } else {
            head = item->next;
        }

        if (item->next != nullptr) {
            item->next->prev = item->prev;
        } else {
            tail = item->prev;
        }

        item->prev = nullptr;
        item->next = nullptr;
        --size;
    }

    Item* pop_tail() noexcept {
        Item* victim = tail;
        if (victim != nullptr) {
            remove(victim);
        }
        return victim;
    }
};

struct SlabPage {
    struct Slot {
        Item* item = nullptr;
    };

    uint64_t id = 0;
    size_t page_size = 0;
    size_t class_id = kUnassignedPageClass;
    size_t slot_size = 0;
    size_t slots_per_page = 0;
    std::vector<std::byte> memory;
    std::vector<Slot> slots;
    std::vector<size_t> free_slots;
    size_t used_count = 0;
    int64_t created_at_ms = 0;
    int64_t last_touch_ms = 0;
    uint64_t access_count = 0;

    SlabPage(uint64_t page_id,
             size_t bytes_per_page,
             size_t owner_class,
             size_t bytes_per_slot,
             size_t slot_count,
             int64_t now_ms)
        : id(page_id),
          page_size(bytes_per_page),
          class_id(owner_class),
          slot_size(bytes_per_slot),
          slots_per_page(slot_count),
          memory(bytes_per_page),
          slots(slot_count),
          created_at_ms(now_ms),
          last_touch_ms(now_ms) {
        free_slots.reserve(slot_count);
        for (size_t index = slot_count; index > 0; --index) {
            free_slots.push_back(index - 1U);
        }
    }

    void reformat(size_t owner_class,
                  size_t bytes_per_slot,
                  size_t slot_count,
                  int64_t now_ms) {
        class_id = owner_class;
        slot_size = bytes_per_slot;
        slots_per_page = slot_count;
        slots.assign(slot_count, Slot{});
        free_slots.clear();
        free_slots.reserve(slot_count);
        for (size_t index = slot_count; index > 0; --index) {
            free_slots.push_back(index - 1U);
        }
        used_count = 0;
        created_at_ms = now_ms;
        last_touch_ms = now_ms;
        access_count = 0;
    }

    size_t take_free_slot() noexcept {
        if (free_slots.empty()) {
            return kInvalidClass;
        }
        const size_t index = free_slots.back();
        free_slots.pop_back();
        return index;
    }
};

class PagePool {
public:
    explicit PagePool(CacheConfig config) : config_(std::move(config)) {}

    SlabPage* allocate(size_t class_id,
                       size_t slot_size,
                       size_t slots_per_page,
                       int64_t now_ms) {
        if (!free_pages_.empty()) {
            SlabPage* page = free_pages_.back();
            free_pages_.pop_back();
            page->reformat(class_id, slot_size, slots_per_page, now_ms);
            return page;
        }

        if (all_pages_.size() >= config_.max_pages) {
            return nullptr;
        }

        auto page = std::make_unique<SlabPage>(next_page_id_,
                                              config_.page_size,
                                              class_id,
                                              slot_size,
                                              slots_per_page,
                                              now_ms);
        ++next_page_id_;
        SlabPage* raw = page.get();
        all_pages_.push_back(std::move(page));
        return raw;
    }

    void release(SlabPage* page) noexcept {
        page->class_id = kUnassignedPageClass;
        free_pages_.push_back(page);
    }

    size_t page_count() const noexcept {
        return all_pages_.size();
    }

    size_t free_page_count() const noexcept {
        return free_pages_.size();
    }

private:
    CacheConfig config_;
    std::vector<std::unique_ptr<SlabPage>> all_pages_;
    std::vector<SlabPage*> free_pages_;
    uint64_t next_page_id_ = 1;
};

struct SizeClass {
    size_t id = 0;
    size_t slot_size = 0;
    size_t slots_per_page = 0;
    LruList hot;
    LruList warm;
    LruList cold;
    LruList temp;
    std::vector<SlabPage*> pages;

    uint64_t hits = 0;
    uint64_t expired_evictions = 0;
    uint64_t nonexpired_evictions = 0;
    uint64_t hot_to_warm_promotions = 0;
    uint64_t hot_to_cold_demotions = 0;
    uint64_t cold_to_warm_rescues = 0;
    uint64_t warm_to_cold_demotions = 0;
    uint64_t page_rebalance_removals = 0;
    uint64_t pinned_readers_detached = 0;
    size_t nonexpired_evictions_since_rebalance = 0;
    int64_t last_nonexpired_eviction_ms = -1;

    SizeClass(size_t class_id, size_t bytes_per_slot, size_t page_size)
        : id(class_id),
          slot_size(bytes_per_slot),
          slots_per_page(page_size / bytes_per_slot) {}

    size_t total_slots() const noexcept {
        size_t result = 0;
        for (const SlabPage* page : pages) {
            result += page->slots_per_page;
        }
        return result;
    }
};

enum class RemoveReason : uint8_t {
    Explicit,
    Expired,
    ColdTail,
    WarmPressure,
    HotPressure,
    Capacity,
    PageRebalance,
    Shutdown,
};

struct PageCandidate {
    size_t donor_class = kInvalidClass;
    SlabPage* page = nullptr;
    uint64_t score = 0;
    size_t used_slots = 0;
    size_t expired_items = 0;
    size_t stale_items = 0;
    size_t pinned_reader_items = 0;
    size_t reclaimable_items = 0;
    double expired_ratio = 0.0;
    double stale_ratio = 0.0;
    double reclaimable_ratio = 0.0;
    int64_t page_idle_ms = 0;
    bool eligible = false;
};

bool item_is_expired(const Item& item, int64_t now_ms) noexcept {
    return item.expires_at_ms != NO_TTL_MS && now_ms >= item.expires_at_ms;
}

bool item_is_low_heat(const Item& item,
                      int64_t now_ms,
                      int64_t stale_item_age) noexcept {
    if (item_is_expired(item, now_ms)) {
        return true;
    }
    const int64_t idle = now_ms >= item.last_access_ms
                             ? now_ms - item.last_access_ms
                             : 0;
    if (idle >= stale_item_age) {
        return true;
    }
    return item.generation == Generation::Cold &&
           (item.flags & ITEM_ACTIVE) == 0U && item.hits <= 1U;
}

PageCandidate evaluate_page(size_t donor_class,
                            SlabPage& page,
                            int64_t now_ms,
                            const RebalanceConfig& config) {
    PageCandidate candidate;
    candidate.donor_class = donor_class;
    candidate.page = &page;
    candidate.page_idle_ms = now_ms >= page.last_touch_ms
                                  ? now_ms - page.last_touch_ms
                                  : 0;

    for (const SlabPage::Slot& slot : page.slots) {
        const Item* item = slot.item;
        if (item == nullptr) {
            continue;
        }
        ++candidate.used_slots;
        const bool expired = item_is_expired(*item, now_ms);
        const bool low_heat =
            item_is_low_heat(*item, now_ms, config.stale_item_age_ms);
        const bool pinned = item->reader_reference_count() > 1;

        if (expired) {
            ++candidate.expired_items;
        }
        const int64_t item_idle = now_ms >= item->last_access_ms
                                      ? now_ms - item->last_access_ms
                                      : 0;
        if (item_idle >= config.stale_item_age_ms) {
            ++candidate.stale_items;
        }
        if (low_heat || pinned) {
            ++candidate.reclaimable_items;
        }
        if (pinned) {
            ++candidate.pinned_reader_items;
        }
    }

    candidate.expired_ratio = ratio_of(candidate.expired_items, candidate.used_slots);
    candidate.stale_ratio = ratio_of(candidate.stale_items, candidate.used_slots);
    candidate.reclaimable_ratio =
        ratio_of(candidate.reclaimable_items, candidate.used_slots);

    const bool old_page = candidate.page_idle_ms >= config.stale_page_age_ms;
    const bool high_expiry = candidate.expired_ratio >= config.expired_page_ratio;
    const bool high_staleness = candidate.stale_ratio >= config.stale_page_ratio;
    const bool enough_reclaimable =
        candidate.reclaimable_ratio >= config.reclaimable_page_ratio;
    candidate.eligible = candidate.used_slots > 0 && enough_reclaimable &&
                         (high_expiry || high_staleness || old_page);

    candidate.score = static_cast<uint64_t>(candidate.expired_items) * 10000ULL +
                      static_cast<uint64_t>(candidate.stale_items) * 100ULL +
                      static_cast<uint64_t>(candidate.reclaimable_items) * 10ULL +
                      static_cast<uint64_t>(candidate.used_slots);
    return candidate;
}

}  // namespace

class SlabCache::Impl {
public:
    CacheConfig config_;
    std::unique_ptr<PagePool> pool_;
    std::vector<SizeClass> classes_;
    std::unordered_map<std::string, Item*> index_;

    mutable std::mutex mutex_;
    std::mutex lifecycle_mutex_;
    std::condition_variable lifecycle_cv_;
    std::thread worker_;
    bool stopping_ = false;
    bool background_running_ = false;

    uint64_t total_hits_ = 0;
    uint64_t total_misses_ = 0;
    uint64_t rebalance_cycles_ = 0;
    uint64_t migrated_pages_ = 0;
    int64_t last_rebalance_ms_ = std::numeric_limits<int64_t>::min();

    explicit Impl(CacheConfig config)
        : config_(std::move(config)),
          pool_(std::make_unique<PagePool>(config_)) {
        validate_config();
        build_size_classes();
        if (config_.start_background) {
            start_background(config_.background_interval_ms);
        }
    }

    ~Impl() {
        stop_background();
        std::lock_guard<std::mutex> lock(mutex_);
        drain_shutdown();
    }

    int64_t now_ms() const {
        if (config_.clock) {
            return config_.clock();
        }
        return default_clock_ms();
    }

    void validate_config() const {
        if (config_.page_size == 0 || config_.min_slot_size == 0) {
            throw std::invalid_argument("page_size and min_slot_size must be positive");
        }
        if (config_.min_slot_size > config_.page_size) {
            throw std::invalid_argument("min_slot_size cannot exceed page_size");
        }
        if (config_.growth_denominator == 0 ||
            config_.growth_numerator <= config_.growth_denominator) {
            throw std::invalid_argument("growth factor must be numerator/denominator > 1");
        }
        if (config_.max_pages == 0) {
            throw std::invalid_argument("max_pages must be positive");
        }
        if (!(config_.hot_ratio > 0.0 && config_.hot_ratio <= 1.0) ||
            !(config_.warm_ratio > 0.0 && config_.warm_ratio <= 1.0) ||
            config_.hot_ratio > config_.warm_ratio) {
            throw std::invalid_argument("ratios must satisfy 0 < hot_ratio <= warm_ratio <= 1");
        }
        const RebalanceConfig& rebalance = config_.rebalance;
        if (rebalance.expired_page_ratio < 0.0 || rebalance.expired_page_ratio > 1.0 ||
            rebalance.stale_page_ratio < 0.0 || rebalance.stale_page_ratio > 1.0 ||
            rebalance.reclaimable_page_ratio < 0.0 ||
            rebalance.reclaimable_page_ratio > 1.0) {
            throw std::invalid_argument("rebalance ratios must be in [0, 1]");
        }
        if (config_.temp_ttl_threshold_ms < 0 ||
            rebalance.stale_page_age_ms < 0 ||
            rebalance.stale_item_age_ms < 0 ||
            rebalance.cooldown_ms < 0) {
            throw std::invalid_argument("time thresholds must be non-negative");
        }
    }

    void build_size_classes() {
        classes_.reserve(64);
        size_t slot_size = config_.min_slot_size;
        while (true) {
            if (slot_size > config_.page_size) {
                break;
            }
            classes_.emplace_back(classes_.size(), slot_size, config_.page_size);
            if (slot_size >= config_.page_size) {
                break;
            }
            slot_size = geometric_next_size(
                slot_size, config_.growth_numerator, config_.growth_denominator);
        }
        if (classes_.empty() || classes_.back().slot_size != config_.page_size) {
            classes_.emplace_back(classes_.size(), config_.page_size, config_.page_size);
        }
    }

    size_t class_id_for_size(size_t required_bytes) const noexcept {
        for (size_t id = 0; id < classes_.size(); ++id) {
            if (classes_[id].slot_size >= required_bytes) {
                return id;
            }
        }
        return kInvalidClass;
    }

    size_t quota_for(const SizeClass& size_class, double ratio) const noexcept {
        const size_t slots = size_class.total_slots();
        if (slots == 0) {
            return 0;
        }
        size_t quota = static_cast<size_t>(std::floor(static_cast<double>(slots) * ratio));
        if (quota == 0) {
            quota = 1;
        }
        return std::min(quota, slots);
    }

    size_t hot_quota(const SizeClass& size_class) const noexcept {
        return quota_for(size_class, config_.hot_ratio);
    }

    size_t warm_quota(const SizeClass& size_class) const noexcept {
        return quota_for(size_class, config_.warm_ratio);
    }

    bool is_temp_ttl(int64_t ttl_ms) const noexcept {
        return ttl_ms >= 0 && ttl_ms < config_.temp_ttl_threshold_ms;
    }

    struct SlotLocation {
        SlabPage* page = nullptr;
        size_t index = kInvalidClass;
    };

    SlotLocation allocate_slot(SizeClass& size_class, int64_t now_ms) {
        for (SlabPage* page : size_class.pages) {
            const size_t index = page->take_free_slot();
            if (index != kInvalidClass) {
                return SlotLocation{page, index};
            }
        }

        SlabPage* page = pool_->allocate(size_class.id,
                                         size_class.slot_size,
                                         size_class.slots_per_page,
                                         now_ms);
        if (page == nullptr) {
            return SlotLocation{};
        }
        size_class.pages.push_back(page);
        const size_t index = page->take_free_slot();
        if (index == kInvalidClass) {
            throw std::runtime_error("newly formatted slab page has no free slot");
        }
        return SlotLocation{page, index};
    }

    void remove_item(Item* item, RemoveReason reason, int64_t now_ms) {
        SizeClass& size_class = classes_[item->class_id];

        switch (item->generation) {
            case Generation::Hot:
                size_class.hot.remove(item);
                break;
            case Generation::Warm:
                size_class.warm.remove(item);
                break;
            case Generation::Cold:
                size_class.cold.remove(item);
                break;
            case Generation::Temp:
                size_class.temp.remove(item);
                break;
        }

        const auto map_it = index_.find(item->key);
        if (map_it != index_.end()) {
            index_.erase(map_it);
        }

        if (item->owner_page != nullptr) {
            SlabPage* page = static_cast<SlabPage*>(item->owner_page);
            if (item->slot_index < page->slots.size() &&
                page->slots[item->slot_index].item == item) {
                page->slots[item->slot_index].item = nullptr;
                page->free_slots.push_back(item->slot_index);
                --page->used_count;
            }
            item->owner_page = nullptr;
            item->page_id = 0;
            item->slot_index = 0;
        }

        switch (reason) {
            case RemoveReason::Expired:
                ++size_class.expired_evictions;
                break;
            case RemoveReason::ColdTail:
            case RemoveReason::WarmPressure:
            case RemoveReason::HotPressure:
            case RemoveReason::Capacity:
                ++size_class.nonexpired_evictions;
                ++size_class.nonexpired_evictions_since_rebalance;
                size_class.last_nonexpired_eviction_ms = now_ms;
                break;
            case RemoveReason::PageRebalance:
                ++size_class.page_rebalance_removals;
                break;
            case RemoveReason::Explicit:
            case RemoveReason::Shutdown:
                break;
        }

        item->release();
    }

    void enforce_warm_quota(SizeClass& size_class) {
        const size_t quota = warm_quota(size_class);
        while (size_class.warm.size > quota) {
            Item* victim = size_class.warm.tail;
            size_class.warm.remove(victim);
            victim->generation = Generation::Cold;
            size_class.cold.push_front(victim);
            ++size_class.warm_to_cold_demotions;
        }
    }

    void enforce_hot_quota(SizeClass& size_class) {
        const size_t quota = hot_quota(size_class);
        while (size_class.hot.size > quota) {
            Item* victim = size_class.hot.tail;
            size_class.hot.remove(victim);

            if ((victim->flags & ITEM_ACTIVE) != 0U) {
                victim->flags &= ~ITEM_ACTIVE;
                victim->generation = Generation::Warm;
                size_class.warm.push_front(victim);
                ++size_class.hot_to_warm_promotions;
            } else {
                victim->generation = Generation::Cold;
                size_class.cold.push_front(victim);
                ++size_class.hot_to_cold_demotions;
            }

            enforce_warm_quota(size_class);
        }
    }

    bool reclaim_one_slot(SizeClass& size_class, int64_t now_ms) {
        while (true) {
            Item* victim = nullptr;
            RemoveReason reason = RemoveReason::Capacity;

            if (!size_class.temp.empty()) {
                victim = size_class.temp.tail;
                reason = item_is_expired(*victim, now_ms) ? RemoveReason::Expired
                                                           : RemoveReason::Capacity;
            }

            if (victim == nullptr && !size_class.cold.empty()) {
                Item* tail = size_class.cold.tail;
                if (item_is_expired(*tail, now_ms)) {
                    victim = tail;
                    reason = RemoveReason::Expired;
                } else if ((tail->flags & ITEM_ACTIVE) != 0U) {
                    size_class.cold.remove(tail);
                    tail->flags &= ~ITEM_ACTIVE;
                    tail->generation = Generation::Warm;
                    size_class.warm.push_front(tail);
                    ++size_class.cold_to_warm_rescues;
                    enforce_warm_quota(size_class);
                    continue;
                } else {
                    victim = tail;
                    reason = RemoveReason::ColdTail;
                }
            }

            if (victim == nullptr && !size_class.warm.empty()) {
                victim = size_class.warm.tail;
                reason = RemoveReason::WarmPressure;
            }

            if (victim == nullptr && !size_class.hot.empty()) {
                victim = size_class.hot.tail;
                reason = RemoveReason::HotPressure;
            }

            if (victim == nullptr) {
                return false;
            }

            remove_item(victim, reason, now_ms);
            return true;
        }
    }

    PutStatus put_bytes(const std::string& key,
                         const void* data,
                         size_t size,
                         int64_t ttl_ms) {
        std::lock_guard<std::mutex> lock(mutex_);

        if (key.empty()) {
            return PutStatus::InvalidKey;
        }
        if (ttl_ms != NO_TTL_MS && ttl_ms < 0) {
            return PutStatus::InvalidKey;
        }
        if (data == nullptr && size != 0) {
            return PutStatus::InvalidKey;
        }

        const size_t required_bytes = key.size() + size;
        if (required_bytes > config_.page_size) {
            return PutStatus::ValueTooLarge;
        }
        const size_t class_id = class_id_for_size(required_bytes);
        if (class_id == kInvalidClass) {
            return PutStatus::ValueTooLarge;
        }

        const int64_t current_ms = now_ms();
        const auto existing = index_.find(key);
        if (existing != index_.end()) {
            remove_item(existing->second, RemoveReason::Explicit, current_ms);
        }

        SizeClass& size_class = classes_[class_id];
        SlotLocation location = allocate_slot(size_class, current_ms);
        if (location.page == nullptr) {
            if (!reclaim_one_slot(size_class, current_ms)) {
                return PutStatus::OutOfPages;
            }
            location = allocate_slot(size_class, current_ms);
            if (location.page == nullptr) {
                return PutStatus::OutOfPages;
            }
        }

        std::unique_ptr<Item> owned_item(new Item());
        Item* item = owned_item.get();
        item->key = key;
        if (size != 0) {
            const auto* bytes = static_cast<const uint8_t*>(data);
            item->value.assign(bytes, bytes + size);
        }
        item->created_at_ms = current_ms;
        item->last_access_ms = current_ms;
        if (ttl_ms >= 0) {
            const int64_t max_time = std::numeric_limits<int64_t>::max();
            if (ttl_ms > max_time - current_ms) {
                item->expires_at_ms = max_time;
            } else {
                item->expires_at_ms = current_ms + ttl_ms;
            }
        }
        item->class_id = class_id;
        item->page_id = location.page->id;
        item->slot_index = location.index;
        item->owner_page = location.page;

        index_.emplace(item->key, item);
        owned_item.release();

        location.page->slots[location.index].item = item;
        ++location.page->used_count;

        if (is_temp_ttl(ttl_ms)) {
            item->generation = Generation::Temp;
            size_class.temp.push_front(item);
        } else {
            item->generation = Generation::Hot;
            size_class.hot.push_front(item);
            enforce_hot_quota(size_class);
        }

        return PutStatus::Ok;
    }

    ItemRef get(const std::string& key) {
        std::lock_guard<std::mutex> lock(mutex_);
        const int64_t current_ms = now_ms();

        const auto found = index_.find(key);
        if (found == index_.end()) {
            ++total_misses_;
            return ItemRef{};
        }

        Item* item = found->second;
        SizeClass& size_class = classes_[item->class_id];
        if (item_is_expired(*item, current_ms)) {
            ++total_misses_;
            remove_item(item, RemoveReason::Expired, current_ms);
            return ItemRef{};
        }

        ++total_hits_;
        ++size_class.hits;
        ++item->hits;
        item->last_access_ms = current_ms;
        if (item->owner_page != nullptr) {
            SlabPage* page = static_cast<SlabPage*>(item->owner_page);
            page->last_touch_ms = current_ms;
            ++page->access_count;
        }

        // The second and later hits only set the sticky generation marker.
        // List relocation is deferred until an LRU queue boundary is aged.
        if (item->hits >= 2U) {
            item->flags |= ITEM_ACTIVE;
        }

        return ItemRef(item);
    }

    bool erase(const std::string& key) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = index_.find(key);
        if (found == index_.end()) {
            return false;
        }
        remove_item(found->second, RemoveReason::Explicit, now_ms());
        return true;
    }

    std::optional<ItemInfo> inspect(const std::string& key) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = index_.find(key);
        if (found == index_.end()) {
            return std::nullopt;
        }

        const Item* item = found->second;
        ItemInfo info;
        info.key = item->key;
        info.generation = item->generation;
        info.flags = item->flags;
        info.hits = item->hits;
        info.created_at_ms = item->created_at_ms;
        info.last_access_ms = item->last_access_ms;
        info.expires_at_ms = item->expires_at_ms;
        info.class_id = item->class_id;
        info.page_id = item->page_id;
        info.slot_index = item->slot_index;
        info.reader_refs = item->reader_reference_count() - 1;
        return info;
    }

    CacheStats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        CacheStats result;
        result.total_items = index_.size();
        result.allocated_pages = pool_->page_count();
        result.free_pages = pool_->free_page_count();
        result.total_hits = total_hits_;
        result.total_misses = total_misses_;
        result.rebalance_cycles = rebalance_cycles_;
        result.migrated_pages = migrated_pages_;

        result.classes.reserve(classes_.size());
        for (const SizeClass& size_class : classes_) {
            ClassStats current;
            current.id = size_class.id;
            current.slot_size = size_class.slot_size;
            current.slots_per_page = size_class.slots_per_page;
            current.pages = size_class.pages.size();
            current.total_slots = size_class.total_slots();
            current.used_slots = 0;
            for (const SlabPage* page : size_class.pages) {
                current.used_slots += page->used_count;
                current.page_ids.push_back(page->id);
            }
            current.hot_items = size_class.hot.size;
            current.warm_items = size_class.warm.size;
            current.cold_items = size_class.cold.size;
            current.temp_items = size_class.temp.size;
            current.hot_quota = hot_quota(size_class);
            current.warm_quota = warm_quota(size_class);
            current.hits = size_class.hits;
            current.expired_evictions = size_class.expired_evictions;
            current.nonexpired_evictions = size_class.nonexpired_evictions;
            current.hot_to_warm_promotions = size_class.hot_to_warm_promotions;
            current.hot_to_cold_demotions = size_class.hot_to_cold_demotions;
            current.cold_to_warm_rescues = size_class.cold_to_warm_rescues;
            current.warm_to_cold_demotions = size_class.warm_to_cold_demotions;
            current.page_rebalance_removals = size_class.page_rebalance_removals;
            current.pinned_readers_detached = size_class.pinned_readers_detached;
            current.nonexpired_evictions_since_rebalance =
                size_class.nonexpired_evictions_since_rebalance;
            current.last_nonexpired_eviction_ms =
                size_class.last_nonexpired_eviction_ms;
            result.classes.push_back(current);
        }
        return result;
    }

    PageMigrationRecord migrate_page(SizeClass& donor,
                                      SizeClass& target,
                                      const PageCandidate& candidate,
                                      int64_t now_ms) {
        SlabPage* page = candidate.page;
        PageMigrationRecord record;
        record.page_id = page->id;
        record.from_class = donor.id;
        record.to_class = target.id;
        record.scanned_slots = page->slots.size();
        record.donor_expired_ratio = candidate.expired_ratio;
        record.donor_stale_ratio = candidate.stale_ratio;

        const auto page_it = std::find(donor.pages.begin(), donor.pages.end(), page);
        if (page_it != donor.pages.end()) {
            *page_it = donor.pages.back();
            donor.pages.pop_back();
        }

        for (size_t slot_index = 0; slot_index < page->slots.size(); ++slot_index) {
            Item* item = page->slots[slot_index].item;
            if (item == nullptr) {
                continue;
            }

            const bool expired = item_is_expired(*item, now_ms);
            const bool low_heat =
                item_is_low_heat(*item, now_ms, config_.rebalance.stale_item_age_ms);
            const bool pinned = item->reader_reference_count() > 1;

            if (pinned) {
                ++record.pinned_reader_items;
                ++donor.pinned_readers_detached;
            }
            if (expired) {
                ++record.expired_items;
            } else if (low_heat) {
                ++record.low_heat_items;
            }

            // Removing the cache-owned reference either deletes the item or
            // leaves it alive solely through an external ItemRef. The slot and
            // page are cleared before the page is reformatted.
            remove_item(item, RemoveReason::PageRebalance, now_ms);
        }

        pool_->release(page);
        SlabPage* moved_page = pool_->allocate(target.id,
                                               target.slot_size,
                                               target.slots_per_page,
                                               now_ms);
        if (moved_page == nullptr) {
            throw std::runtime_error("slab page could not be reformatted for target class");
        }
        target.pages.push_back(moved_page);

        enforce_quotas_after_page_change(donor);
        enforce_quotas_after_page_change(target);

        ++migrated_pages_;
        return record;
    }

    void enforce_quotas_after_page_change(SizeClass& size_class) {
        enforce_warm_quota(size_class);
        enforce_hot_quota(size_class);
    }

    RebalanceReport rebalance_once() {
        std::lock_guard<std::mutex> lock(mutex_);
        const int64_t current_ms = now_ms();
        RebalanceReport report;
        report.now_ms = current_ms;

        const RebalanceConfig& rebalance = config_.rebalance;
        if (!rebalance.enabled) {
            return report;
        }
        if (last_rebalance_ms_ != std::numeric_limits<int64_t>::min() &&
            rebalance.cooldown_ms > 0 &&
            current_ms - last_rebalance_ms_ < rebalance.cooldown_ms) {
            return report;
        }

        last_rebalance_ms_ = current_ms;
        ++rebalance_cycles_;
        report.cycles = 1;

        size_t migrations_this_call = 0;
        for (size_t hungry_id = 0;
             hungry_id < classes_.size() &&
             migrations_this_call < rebalance.max_pages_per_cycle;
             ++hungry_id) {
            SizeClass& hungry = classes_[hungry_id];
            if (hungry.nonexpired_evictions_since_rebalance <
                rebalance.hungry_eviction_threshold) {
                continue;
            }

            bool found_candidate = false;
            PageCandidate best;
            for (size_t donor_id = 0; donor_id < classes_.size(); ++donor_id) {
                if (donor_id == hungry_id) {
                    continue;
                }
                SizeClass& donor = classes_[donor_id];
                for (SlabPage* page : donor.pages) {
                    PageCandidate candidate =
                        evaluate_page(donor_id, *page, current_ms, rebalance);
                    if (!candidate.eligible) {
                        continue;
                    }
                    if (!found_candidate || candidate.score > best.score) {
                        best = candidate;
                        found_candidate = true;
                    }
                }
            }

            if (!found_candidate) {
                continue;
            }

            report.migrations.push_back(
                migrate_page(classes_[best.donor_class], hungry, best, current_ms));
            hungry.nonexpired_evictions_since_rebalance = 0;
            ++migrations_this_call;
        }

        return report;
    }

    void start_background(int64_t interval_ms) {
        if (interval_ms <= 0) {
            interval_ms = 1000;
        }
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
        if (background_running_) {
            return;
        }
        stopping_ = false;
        background_running_ = true;
        worker_ = std::thread([this, interval_ms]() {
            std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_);
            while (!stopping_) {
                const bool should_stop = lifecycle_cv_.wait_for(
                    lifecycle_lock,
                    std::chrono::milliseconds(interval_ms),
                    [this]() noexcept { return stopping_; });
                if (should_stop) {
                    break;
                }
                lifecycle_lock.unlock();
                try {
                    (void)rebalance_once();
                } catch (const std::exception&) {
                    // A background rebalance failure must not kill a server.
                }
                lifecycle_lock.lock();
            }
            background_running_ = false;
        });
    }

    void stop_background() noexcept {
        {
            std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
            stopping_ = true;
            lifecycle_cv_.notify_all();
        }
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    bool background_running() {
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
        return background_running_;
    }

    void drain_shutdown() {
        while (!index_.empty()) {
            Item* item = index_.begin()->second;
            remove_item(item, RemoveReason::Shutdown, now_ms());
        }
    }
};

SlabCache::SlabCache(CacheConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

SlabCache::~SlabCache() = default;

PutStatus SlabCache::put(const std::string& key,
                         const std::vector<uint8_t>& value,
                         int64_t ttl_ms) {
    return impl_->put_bytes(key, value.data(), value.size(), ttl_ms);
}

PutStatus SlabCache::put_bytes(const std::string& key,
                               const void* data,
                               size_t size,
                               int64_t ttl_ms) {
    return impl_->put_bytes(key, data, size, ttl_ms);
}

ItemRef SlabCache::get(const std::string& key) {
    return impl_->get(key);
}

bool SlabCache::erase(const std::string& key) {
    return impl_->erase(key);
}

std::optional<ItemInfo> SlabCache::inspect(const std::string& key) const {
    return impl_->inspect(key);
}

CacheStats SlabCache::stats() const {
    return impl_->stats();
}

size_t SlabCache::class_id_for_size(size_t required_bytes) const {
    return impl_->class_id_for_size(required_bytes);
}

int64_t SlabCache::now_ms() const {
    return impl_->now_ms();
}

const CacheConfig& SlabCache::config() const noexcept {
    return impl_->config_;
}

RebalanceReport SlabCache::rebalance_once() {
    return impl_->rebalance_once();
}

void SlabCache::start_background(int64_t interval_ms) {
    impl_->start_background(interval_ms);
}

void SlabCache::stop_background() noexcept {
    impl_->stop_background();
}

bool SlabCache::background_running() const noexcept {
    return impl_->background_running();
}

const char* generation_name(Generation generation) noexcept {
    switch (generation) {
        case Generation::Hot:
            return "HOT";
        case Generation::Warm:
            return "WARM";
        case Generation::Cold:
            return "COLD";
        case Generation::Temp:
            return "TEMP";
    }
    return "UNKNOWN";
}

const char* put_status_name(PutStatus status) noexcept {
    switch (status) {
        case PutStatus::Ok:
            return "OK";
        case PutStatus::InvalidKey:
            return "InvalidKey";
        case PutStatus::ValueTooLarge:
            return "ValueTooLarge";
        case PutStatus::OutOfPages:
            return "OutOfPages";
    }
    return "Unknown";
}

}  // namespace gsb::slab
