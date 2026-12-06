#pragma once

#include <condition_variable>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "drbdal/bitmap.hpp"
#include "drbdal/transaction_log.hpp"
#include "drbdal/types.hpp"

namespace drbdal {

struct AcquireResult {
    AlStatus status = AlStatus::Ok;
    uint32_t slot = 0;
    uint64_t sequence = 0;  // AL transaction sequence, 0 on pure cache hit
    bool cache_hit = false;
};

// Reference-counted active-extent LRU cache.
//
// An extent with refcnt > 0 models an in-flight write and can never be
// evicted. When every slot is pinned, tryAcquire() reports AlStatus::Starved
// and acquire() blocks until a release() frees an evictable slot.
class AlLruCache {
public:
    explicit AlLruCache(uint32_t capacity);
    AlLruCache(uint32_t capacity,
               std::shared_ptr<AlTransactionLog> transaction_log);

    // Non-blocking extent acquisition (write path entry point).
    AcquireResult tryAcquire(ExtentId extent);

    // Blocking variant: waits instead of returning Starved.
    AcquireResult acquire(ExtentId extent);

    // Drops one in-flight reference. The last release unblocks waiters.
    void release(ExtentId extent);

    // Rebuilds cache state from a recovered AL snapshot.
    void restore(const RecoveryResult& result);

    // Replays the AL log, restores cache state and marks every recovered
    // 4 MiB active extent dirty in the out-of-sync bitmap.
    RecoveryResult recoverAndMark(OutOfSyncBitmap& bitmap);

    uint32_t capacity() const noexcept;
    uint32_t occupied() const;
    uint32_t pinnedCount() const;
    uint32_t refCount(ExtentId extent) const;
    bool contains(ExtentId extent) const;
    std::vector<ExtentId> activeExtents() const;
    std::vector<SlotExtent> slotMappings() const;

private:
    struct Entry {
        ExtentId extent = kInvalidExtent;
        bool used = false;
        uint32_t refcnt = 0;
        std::list<uint32_t>::iterator lru_it{};
    };

    AcquireResult acquireLocked(std::unique_lock<std::mutex>& lock,
                                ExtentId extent, bool blocking);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    uint32_t capacity_;
    std::shared_ptr<AlTransactionLog> log_;
    std::vector<Entry> entries_;
    std::list<uint32_t> lru_;  // slot ids, front = LRU, back = MRU
    std::unordered_map<ExtentId, uint32_t> extent_to_slot_;
};

}  // namespace drbdal
