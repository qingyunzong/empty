#include "drbdal/al_cache.hpp"

#include <algorithm>
#include <utility>

namespace drbdal {

AlLruCache::AlLruCache(uint32_t capacity)
    : AlLruCache(capacity, nullptr) {}

AlLruCache::AlLruCache(uint32_t capacity,
                       std::shared_ptr<AlTransactionLog> transaction_log)
    : capacity_(capacity),
      log_(std::move(transaction_log)),
      entries_(capacity) {
    if (capacity_ == 0u) {
        throw AlError(AlStatus::InvalidArgument,
                      "AL cache capacity must be >= 1");
    }
    extent_to_slot_.reserve(capacity_);
}

AcquireResult AlLruCache::tryAcquire(ExtentId extent) {
    std::unique_lock<std::mutex> lock(mutex_);
    return acquireLocked(lock, extent, false);
}

AcquireResult AlLruCache::acquire(ExtentId extent) {
    std::unique_lock<std::mutex> lock(mutex_);
    return acquireLocked(lock, extent, true);
}

AcquireResult AlLruCache::acquireLocked(std::unique_lock<std::mutex>& lock,
                                        ExtentId extent, bool blocking) {
    auto found = extent_to_slot_.find(extent);
    if (found != extent_to_slot_.end()) {
        Entry& entry = entries_[found->second];
        ++entry.refcnt;
        lru_.splice(lru_.end(), lru_, entry.lru_it);
        return AcquireResult{AlStatus::Ok, found->second, 0u, true};
    }

    auto choose_slot = [&]() -> int32_t {
        for (uint32_t slot = 0; slot < capacity_; ++slot) {
            if (!entries_[slot].used) {
                return static_cast<int32_t>(slot);
            }
        }
        for (uint32_t slot : lru_) {
            if (entries_[slot].refcnt == 0u) {
                return static_cast<int32_t>(slot);
            }
        }
        return -1;
    };

    int32_t slot = choose_slot();
    if (slot < 0) {
        if (!blocking) {
            return AcquireResult{AlStatus::Starved, 0u, 0u, false};
        }
        cv_.wait(lock, [&] { return choose_slot() >= 0; });
        slot = choose_slot();
    }

    Entry& target = entries_[static_cast<uint32_t>(slot)];
    const ExtentId outgoing =
        target.used ? target.extent : kInvalidExtent;

    // The swap transaction must hit durable storage before cache state changes.
    uint64_t sequence = 0;
    if (log_) {
        sequence = log_->append(static_cast<uint32_t>(slot), extent, outgoing);
    }

    if (target.used) {
        extent_to_slot_.erase(target.extent);
        lru_.erase(target.lru_it);
    }
    target.used = true;
    target.extent = extent;
    target.refcnt = 1u;
    lru_.push_back(static_cast<uint32_t>(slot));
    target.lru_it = std::prev(lru_.end());
    extent_to_slot_[extent] = static_cast<uint32_t>(slot);

    return AcquireResult{AlStatus::Ok, static_cast<uint32_t>(slot), sequence,
                         false};
}

void AlLruCache::release(ExtentId extent) {
    std::lock_guard<std::mutex> guard(mutex_);
    auto found = extent_to_slot_.find(extent);
    if (found == extent_to_slot_.end()) {
        throw AlError(AlStatus::InvalidArgument,
                      "release of unknown active extent");
    }
    Entry& entry = entries_[found->second];
    if (entry.refcnt == 0u) {
        throw AlError(AlStatus::InvalidArgument,
                      "release underflow on active extent");
    }
    --entry.refcnt;
    if (entry.refcnt == 0u) {
        cv_.notify_all();
    }
}

void AlLruCache::restore(const RecoveryResult& result) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (result.slot_mappings.size() > capacity_) {
        throw AlError(AlStatus::InvalidArgument,
                      "recovered AL mapping exceeds cache capacity");
    }
    lru_.clear();
    extent_to_slot_.clear();
    for (Entry& entry : entries_) {
        entry = Entry{};
    }
    // Restore in ascending slot order; lower slot ids become LRU-ish.
    for (const SlotExtent& mapping : result.slot_mappings) {
        if (mapping.slot >= capacity_) {
            throw AlError(AlStatus::InvalidArgument,
                          "recovered slot index out of range");
        }
        Entry& entry = entries_[mapping.slot];
        if (entry.used) {
            throw AlError(AlStatus::CorruptLog,
                          "duplicate slot in recovered AL mapping");
        }
        if (extent_to_slot_.count(mapping.extent) != 0u) {
            throw AlError(AlStatus::CorruptLog,
                          "duplicate extent in recovered AL mapping");
        }
        entry.used = true;
        entry.extent = mapping.extent;
        entry.refcnt = 0u;
        lru_.push_back(mapping.slot);
        entry.lru_it = std::prev(lru_.end());
        extent_to_slot_[mapping.extent] = mapping.slot;
    }
}

RecoveryResult AlLruCache::recoverAndMark(OutOfSyncBitmap& bitmap) {
    if (!log_) {
        throw AlError(AlStatus::InvalidArgument,
                      "recoverAndMark requires a transaction log");
    }
    RecoveryResult result = log_->recover();
    restore(result);
    for (ExtentId extent : result.active_extents) {
        bitmap.markExtent(extent);
    }
    return result;
}

uint32_t AlLruCache::capacity() const noexcept {
    return capacity_;
}

uint32_t AlLruCache::occupied() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return static_cast<uint32_t>(lru_.size());
}

uint32_t AlLruCache::pinnedCount() const {
    std::lock_guard<std::mutex> guard(mutex_);
    uint32_t pinned = 0;
    for (const Entry& entry : entries_) {
        if (entry.used && entry.refcnt > 0u) {
            ++pinned;
        }
    }
    return pinned;
}

uint32_t AlLruCache::refCount(ExtentId extent) const {
    std::lock_guard<std::mutex> guard(mutex_);
    auto found = extent_to_slot_.find(extent);
    return found == extent_to_slot_.end() ? 0u
                                          : entries_[found->second].refcnt;
}

bool AlLruCache::contains(ExtentId extent) const {
    std::lock_guard<std::mutex> guard(mutex_);
    return extent_to_slot_.count(extent) != 0u;
}

std::vector<ExtentId> AlLruCache::activeExtents() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector<ExtentId> extents;
    extents.reserve(lru_.size());
    for (uint32_t slot : lru_) {
        extents.push_back(entries_[slot].extent);
    }
    return extents;
}

std::vector<SlotExtent> AlLruCache::slotMappings() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector<SlotExtent> mappings;
    mappings.reserve(lru_.size());
    for (uint32_t slot : lru_) {
        mappings.push_back(SlotExtent{slot, entries_[slot].extent});
    }
    std::sort(mappings.begin(), mappings.end(),
              [](const SlotExtent& a, const SlotExtent& b) {
                  return a.slot < b.slot;
              });
    return mappings;
}

}  // namespace drbdal
