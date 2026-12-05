#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lora_sgmv/disk_store.hpp"
#include "lora_sgmv/types.hpp"

namespace lora_sgmv {

enum class EvictionPolicy {
    kLru,       // pure least-recently-used
    kLfu,       // pure least-frequently-used (recency tie-breaks equal heat)
    kWeighted   // recency + heat + load-cost blended score
};

struct PoolConfig {
    // Number of residency slots kept on the simulated device for each rank.
    // Adapters whose rank is absent from this map can never be pinned.
    std::unordered_map<int, int> device_slots_per_rank;
    // Byte budget for the host-memory cache tier (0 disables host caching).
    std::size_t host_cache_bytes = 0;
    EvictionPolicy policy = EvictionPolicy::kWeighted;
    // Blend weights used by EvictionPolicy::kWeighted.
    float weight_recency = 1.0f;
    float weight_frequency = 1.0f;
    float weight_load_cost = 1.0f;
};

struct PoolStats {
    std::uint64_t device_hits = 0;
    std::uint64_t host_hits = 0;
    std::uint64_t disk_loads = 0;
    std::uint64_t device_evictions = 0;
    std::uint64_t host_evictions = 0;
    std::uint64_t pin_failures = 0;
    std::size_t device_bytes_resident = 0;
    std::size_t host_bytes_resident = 0;
};

class AdapterPool;

// RAII reference count on a device-resident adapter. The adapter is immune to
// eviction for as long as any PinGuard referencing it remains alive.
class PinGuard {
public:
    PinGuard() = default;
    PinGuard(AdapterPool* pool, AdapterId id) : pool_(pool), id_(id) {}

    PinGuard(const PinGuard&) = delete;
    PinGuard& operator=(const PinGuard&) = delete;

    PinGuard(PinGuard&& other) noexcept : pool_(other.pool_), id_(other.id_) {
        other.pool_ = nullptr;
        other.id_ = kNoAdapter;
    }

    PinGuard& operator=(PinGuard&& other) noexcept {
        if (this != &other) {
            reset();
            pool_ = other.pool_;
            id_ = other.id_;
            other.pool_ = nullptr;
            other.id_ = kNoAdapter;
        }
        return *this;
    }

    ~PinGuard() { reset(); }

    void reset();

    bool valid() const { return pool_ != nullptr; }
    AdapterId id() const { return id_; }

private:
    AdapterPool* pool_ = nullptr;
    AdapterId id_ = kNoAdapter;
};

// Tiered adapter cache: simulated GPU device slots (partitioned by rank),
// a byte-budgeted host cache, and a backing disk store. Device slots use
// reference-counted pins and a heat/cost-aware eviction score.
class AdapterPool {
public:
    AdapterPool(const DiskStore& disk, PoolConfig config)
        : disk_(disk), config_(std::move(config)) {
        for (const auto& kv : config_.device_slots_per_rank) {
            const int rank = kv.first;
            const int slots = kv.second;
            if (slots <= 0) {
                throw std::invalid_argument(
                    "AdapterPool: slot count must be positive");
            }
            device_.emplace(
                rank, std::vector<DeviceSlot>(static_cast<std::size_t>(slots)));
        }
    }

    // Pins a single adapter, loading it through the cache tiers as needed.
    // Returns an invalid guard when the rank pool is full of pinned adapters,
    // the rank is unsupported, or the id is unknown.
    PinGuard acquire(AdapterId id) {
        if (!tryPin(id)) {
            return PinGuard{};
        }
        return PinGuard(this, id);
    }

    bool tryPin(AdapterId id);

    // All-or-nothing pin of a deduplicated adapter set. Either every adapter
    // ends up resident and pinned, or no state change is made.
    bool tryPinBatch(const std::vector<AdapterId>& ids,
                     std::vector<PinGuard>& guards);

    void release(AdapterId id);

    // Device-resident weight lookup used by the SGMV kernel.
    const AdapterWeights* weights(AdapterId id) const {
        const auto loc = device_index_.find(id);
        if (loc == device_index_.end()) {
            return nullptr;
        }
        return device_.at(loc->second.first)[loc->second.second].weights.get();
    }

    bool isOnDevice(AdapterId id) const {
        return device_index_.find(id) != device_index_.end();
    }

    bool isOnHost(AdapterId id) const {
        return host_.find(id) != host_.end();
    }

    int pinCount(AdapterId id) const {
        const auto loc = device_index_.find(id);
        if (loc == device_index_.end()) {
            return 0;
        }
        return device_.at(loc->second.first)[loc->second.second].pin_count;
    }

    int slotsTotal(int rank) const {
        const auto it = device_.find(rank);
        return it == device_.end() ? 0
                                   : static_cast<int>(it->second.size());
    }

    int slotsFree(int rank) const {
        const auto it = device_.find(rank);
        if (it == device_.end()) {
            return 0;
        }
        int free = 0;
        for (const DeviceSlot& slot : it->second) {
            if (slot.id == kNoAdapter) {
                ++free;
            }
        }
        return free;
    }

    // Reports whether a deduplicated adapter set can be resident at once.
    bool fits(const std::vector<AdapterId>& ids) const;

    const PoolStats& stats() const { return stats_; }
    const PoolConfig& config() const { return config_; }

private:
    struct DeviceSlot {
        AdapterId id = kNoAdapter;
        std::shared_ptr<AdapterWeights> weights;
        std::uint64_t last_used_tick = 0;
        std::uint64_t hit_count = 0;
        int pin_count = 0;
    };

    struct HostEntry {
        std::shared_ptr<AdapterWeights> weights;
        std::uint64_t last_used_tick = 0;
        std::uint64_t hit_count = 0;
    };

    using RankSlot = std::pair<int, std::size_t>;

    float evictionKey(const DeviceSlot& slot) const;
    std::shared_ptr<AdapterWeights> ensureOnDevice(AdapterId id);
    std::shared_ptr<AdapterWeights> loadToHost(AdapterId id);
    void retainOnHost(std::shared_ptr<AdapterWeights> weights);
    bool evictOneDevice(int rank);
    void evictHostUntilFit(std::size_t incoming_bytes);

    const DiskStore& disk_;
    PoolConfig config_;
    PoolStats stats_;
    std::unordered_map<int, std::vector<DeviceSlot>> device_;
    std::unordered_map<AdapterId, RankSlot> device_index_;
    std::unordered_map<AdapterId, HostEntry> host_;
    std::size_t host_bytes_ = 0;
    std::uint64_t tick_ = 0;
};

inline void PinGuard::reset() {
    if (pool_ != nullptr) {
        pool_->release(id_);
        pool_ = nullptr;
        id_ = kNoAdapter;
    }
}

inline float AdapterPool::evictionKey(const DeviceSlot& slot) const {
    const float age = static_cast<float>(tick_ - slot.last_used_tick);
    const float heat = static_cast<float>(slot.hit_count);
    const float cost = static_cast<float>(
        slot.weights != nullptr ? slot.weights->bytes() : std::size_t{0});

    float wr = config_.weight_recency;
    float wf = config_.weight_frequency;
    float wc = config_.weight_load_cost;
    if (config_.policy == EvictionPolicy::kLru) {
        wr = 1.0f;
        wf = 0.0f;
        wc = 0.0f;
    } else if (config_.policy == EvictionPolicy::kLfu) {
        wr = 0.0f;
        wf = 1.0f;
        wc = 0.0f;
    }

    // Log damping keeps one dimension from dominating; higher key = evict first.
    return wr * std::log1p(age) + wc * std::log1p(cost) -
           wf * std::log1p(heat);
}

inline bool AdapterPool::evictOneDevice(int rank) {
    auto& slots = device_.at(rank);
    std::size_t victim = slots.size();
    float best_key = 0.0f;
    for (std::size_t i = 0; i < slots.size(); ++i) {
        DeviceSlot& slot = slots[i];
        if (slot.id == kNoAdapter || slot.pin_count > 0) {
            continue;
        }
        const float key = evictionKey(slot);
        if (victim == slots.size() || key > best_key) {
            victim = i;
            best_key = key;
        }
    }
    if (victim == slots.size()) {
        return false;  // every usable slot is pinned or empty
    }

    DeviceSlot& slot = slots[victim];
    stats_.device_bytes_resident -= slot.weights->bytes();
    device_index_.erase(slot.id);
    slot.id = kNoAdapter;
    slot.weights.reset();
    slot.last_used_tick = 0;
    slot.hit_count = 0;
    ++stats_.device_evictions;
    return true;
}

inline void AdapterPool::evictHostUntilFit(std::size_t incoming_bytes) {
    while (!host_.empty() &&
           host_bytes_ + incoming_bytes > config_.host_cache_bytes) {
        AdapterId victim = kNoAdapter;
        std::uint64_t oldest = 0;
        for (const auto& kv : host_) {
            const AdapterId id = kv.first;
            const HostEntry& entry = kv.second;
            if (victim == kNoAdapter || entry.last_used_tick < oldest) {
                victim = id;
                oldest = entry.last_used_tick;
            }
        }
        const auto it = host_.find(victim);
        host_bytes_ -= it->second.weights->bytes();
        host_.erase(it);
        ++stats_.host_evictions;
    }
}

inline std::shared_ptr<AdapterWeights>
AdapterPool::loadToHost(AdapterId id) {
    if (const auto hit = host_.find(id); hit != host_.end()) {
        ++stats_.host_hits;
        hit->second.last_used_tick = ++tick_;
        ++hit->second.hit_count;
        return hit->second.weights;
    }

    std::size_t from_disk = 0;
    std::shared_ptr<AdapterWeights> loaded = disk_.load(id, from_disk);
    (void)from_disk;
    ++stats_.disk_loads;
    retainOnHost(loaded);
    return loaded;
}

inline void AdapterPool::retainOnHost(
    std::shared_ptr<AdapterWeights> weights) {
    if (config_.host_cache_bytes == 0) {
        return;  // host tier disabled
    }
    const std::size_t incoming = weights->bytes();
    if (incoming > config_.host_cache_bytes) {
        return;  // can never fit; skip caching rather than thrash
    }
    evictHostUntilFit(incoming);
    host_[weights->spec.id] = HostEntry{weights, ++tick_, 1};
    host_bytes_ += incoming;
    stats_.host_bytes_resident = host_bytes_;
}

inline std::shared_ptr<AdapterWeights>
AdapterPool::ensureOnDevice(AdapterId id) {
    if (const auto loc = device_index_.find(id);
        loc != device_index_.end()) {
        DeviceSlot& slot =
            device_.at(loc->second.first)[loc->second.second];
        ++stats_.device_hits;
        slot.last_used_tick = ++tick_;
        ++slot.hit_count;
        return slot.weights;
    }

    const AdapterWeights* on_disk = disk_.peek(id);
    if (on_disk == nullptr) {
        return nullptr;
    }
    const int rank = on_disk->spec.rank;
    const auto pool_it = device_.find(rank);
    if (pool_it == device_.end()) {
        return nullptr;  // unsupported rank
    }

    std::shared_ptr<AdapterWeights> weights = loadToHost(id);

    auto& slots = pool_it->second;
    std::size_t target = slots.size();
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].id == kNoAdapter) {
            target = i;
            break;
        }
    }
    if (target == slots.size() && !evictOneDevice(rank)) {
        return nullptr;
    }
    if (target == slots.size()) {
        for (std::size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].id == kNoAdapter) {
                target = i;
                break;
            }
        }
    }

    DeviceSlot& slot = slots[target];
    slot.id = id;
    slot.weights = std::move(weights);
    slot.last_used_tick = ++tick_;
    slot.hit_count = 1;
    device_index_[id] = RankSlot{rank, target};
    stats_.device_bytes_resident += slot.weights->bytes();
    return slot.weights;
}

inline bool AdapterPool::tryPin(AdapterId id) {
    if (id == kNoAdapter) {
        ++stats_.pin_failures;
        return false;
    }
    if (const auto loc = device_index_.find(id);
        loc != device_index_.end()) {
        DeviceSlot& slot =
            device_.at(loc->second.first)[loc->second.second];
        ++slot.pin_count;
        slot.last_used_tick = ++tick_;
        ++slot.hit_count;
        ++stats_.device_hits;
        return true;
    }

    std::shared_ptr<AdapterWeights> weights = ensureOnDevice(id);
    if (weights == nullptr) {
        ++stats_.pin_failures;
        return false;
    }
    const auto loc = device_index_.find(id);
    ++device_.at(loc->second.first)[loc->second.second].pin_count;
    return true;
}

inline void AdapterPool::release(AdapterId id) {
    const auto loc = device_index_.find(id);
    if (loc == device_index_.end()) {
        throw std::logic_error("AdapterPool::release: adapter not resident");
    }
    DeviceSlot& slot = device_.at(loc->second.first)[loc->second.second];
    if (slot.pin_count <= 0) {
        throw std::logic_error("AdapterPool::release: pin count underflow");
    }
    --slot.pin_count;
}

inline bool AdapterPool::fits(const std::vector<AdapterId>& ids) const {
    std::unordered_map<int, int> needed;
    for (const AdapterId id : ids) {
        if (id == kNoAdapter) {
            continue;
        }
        if (device_index_.find(id) != device_index_.end()) {
            continue;  // already occupies a slot
        }
        const AdapterWeights* on_disk = disk_.peek(id);
        if (on_disk == nullptr) {
            return false;
        }
        const auto rank_it = device_.find(on_disk->spec.rank);
        if (rank_it == device_.end()) {
            return false;  // unsupported rank
        }
        ++needed[on_disk->spec.rank];
    }
    for (const auto& kv : needed) {
        // Capacity is empty slots plus occupied-but-unpinned slots, since the
        // latter are reclaimable through the eviction policy. Pinned slots
        // are guaranteed unavailable and therefore excluded.
        int reclaimable = 0;
        for (const DeviceSlot& slot : device_.at(kv.first)) {
            if (slot.id == kNoAdapter || slot.pin_count == 0) {
                ++reclaimable;
            }
        }
        if (reclaimable < kv.second) {
            return false;
        }
    }
    return true;
}

inline bool AdapterPool::tryPinBatch(
    const std::vector<AdapterId>& ids, std::vector<PinGuard>& guards) {
    std::vector<AdapterId> unique;
    unique.reserve(ids.size());
    {
        std::unordered_map<AdapterId, char> seen;
        seen.reserve(ids.size());
        for (const AdapterId id : ids) {
            if (id == kNoAdapter || seen.find(id) != seen.end()) {
                continue;
            }
            seen.emplace(id, 0);
            unique.push_back(id);
        }
    }

    if (!fits(unique)) {
        ++stats_.pin_failures;
        return false;
    }

    std::vector<AdapterId> pinned_so_far;
    pinned_so_far.reserve(unique.size());
    for (const AdapterId id : unique) {
        if (!tryPin(id)) {
            for (const AdapterId pinned : pinned_so_far) {
                release(pinned);
            }
            ++stats_.pin_failures;
            return false;
        }
        pinned_so_far.push_back(id);
    }

    for (const AdapterId id : unique) {
        guards.emplace_back(this, id);
    }
    return true;
}

}  // namespace lora_sgmv
