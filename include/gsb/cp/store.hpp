#pragma once

#include "gsb/cp/object.hpp"

#include <mutex>
#include <map>
#include <optional>
#include <vector>

namespace gsb::cp {

// Read-only view of the local object cache. DeltaFIFO uses this as its
// `knownObjects` for Replace reconciliation (tombstone synthesis) and for
// periodic Resync injection. An embedding orchestrator may implement this
// interface against its own indexer instead of using ObjectCache.
class IKeyLister {
public:
    virtual ~IKeyLister() = default;
    virtual std::vector<ObjectKey> listKeys() const = 0;
    virtual bool getByKey(const ObjectKey& key, Object& out) const = 0;
};

// Thread-safe in-memory cache keyed by the canonical ObjectKey string. This is
// the "本地缓存" shared by Reflector reconciliation and Resync dedup. The
// consuming controller applies popped deltas via applyDelta().
class ObjectCache : public IKeyLister {
public:
    void upsert(const Object& object);
    bool erase(const ObjectKey& key);
    std::optional<Object> get(const ObjectKey& key) const;

    bool getByKey(const ObjectKey& key, Object& out) const override;
    std::vector<Object> list() const;
    std::vector<ObjectKey> listKeys() const override;
    std::size_t size() const;
    void clear();

    // Atomically replace every cached entry with a fresh List snapshot.
    void replaceAll(std::vector<Object> objects);

    // Apply a consumed delta: Added/Updated/Sync upsert; Deleted removes the
    // key. For a DeletedFinalStateUnknown tombstone the last-known state rides
    // inside Delta.object for finalizer logic; the cache entry itself is removed.
    void applyDelta(const Delta& delta);

private:
    mutable std::mutex mutex_;
    std::map<std::string, Object> objects_;
};

} // namespace gsb::cp
