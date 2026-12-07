#pragma once

#include "gsb/cp/object.hpp"
#include "gsb/cp/stop_token.hpp"
#include "gsb/cp/store.hpp"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace gsb::cp {

// Report of one atomic Replace (full List reconciliation).
struct ReplaceReport {
    std::string resource_version;
    std::size_t synced = 0;
    std::size_t tombstones = 0;
    std::vector<ObjectKey> tombstone_keys;
};

// Outcome of a single Pop attempt.
struct PopOutcome {
    enum class Kind {
        Empty,    // no key queued (popOnce only)
        Popped,   // callback succeeded; batch was consumed
        Retried,  // callback failed; batch (plus concurrent increments) requeued
        Closed,   // FIFO closed
        Stopped,  // stop token signalled while idle
    };

    Kind kind = Kind::Empty;
    ObjectKey key;
    Deltas batch;
    std::string error;
    std::size_t pending_keys = 0;

    bool ok() const { return kind == Kind::Popped; }
};

// Keyed incremental merge queue.
//
// Invariants:
//  - `queue_` is the global FIFO order of object keys that have pending work;
//    different keys are consumed in first-enqueue order.
//  - `items_[key]` is the ordered, compressed change slice for one key.
//  - Every key in `queue_` has a non-empty slice in `items_`.
//  - While a Pop callback runs the key is detached from both structures;
//    concurrent pushes for that key accumulate a fresh slice and re-enqueue
//    the key at the tail. On callback failure the processed batch is merged
//    ahead of those fresh increments and the key is reinserted at the front,
//    so no increment is lost and retry precedes newer work for the same key.
//
// All public methods are thread-safe.
class DeltaFIFO {
public:
    explicit DeltaFIFO(KeyFunc key_func = defaultKeyFunc,
                       IKeyLister* known_objects = nullptr);

    void setKnownObjects(IKeyLister* known_objects);

    // ---- Intake -----------------------------------------------------------

    // Append one delta for `object`'s key, merging it into the key's slice and
    // enqueuing the key at the tail if it is not already pending.
    void push(DeltaType type, const Object& object, bool final_state_unknown = false);
    void add(const Object& object);
    void update(const Object& object);
    void remove(const Object& object);

    // Atomic full-snapshot replacement. Under a single lock it enqueues a Sync
    // delta for every listed object and, when knownObjects is set, synthesizes
    // a DeletedFinalStateUnknown tombstone for every cached key absent from the
    // snapshot (objects that vanished during a 410 disconnect gap).
    ReplaceReport replace(const std::vector<Object>& snapshot,
                          const std::string& resource_version = {});

    // Non-intrusive periodic resync: inject one Sync delta for each key that
    // exists in knownObjects but currently has no pending delta slice. Keys
    // with queued realtime updates are left untouched.
    void resync();

    // ---- Consumption ------------------------------------------------------

    // Perform one Pop step without blocking. Returns Kind::Empty when no key
    // is queued. The callback runs without the internal lock held so concurrent
    // intake can proceed.
    PopOutcome popOnce(const PopCallback& callback);

    // Block until a key is available (or the FIFO is closed / stop token
    // fires), then run one Pop step. A failed callback yields Kind::Retried
    // and the batch is requeued; callers drive a retry loop.
    PopOutcome pop(const PopCallback& callback, const StopToken* stop = nullptr);

    // Wake blocked consumers; subsequent pop calls return Kind::Closed.
    void close();

    // ---- Introspection (deterministic test/observability surface) ----------

    std::size_t pendingKeyCount() const;
    std::size_t queueLength() const;
    std::size_t totalDeltaCount() const;
    bool hasPendingKey(const ObjectKey& key) const;
    std::vector<ObjectKey> queueKeys() const;
    std::vector<Delta> deltasForKey(const ObjectKey& key) const;
    bool isClosed() const;

    // Collapse every maximal run of consecutive Deleted deltas into a single
    // Deleted carrying the newest state (the last delta in the run).
    static Deltas compressConsecutiveDeletes(Deltas deltas);

private:
    void queueActionLocked(DeltaType type, const Object& object, bool final_state_unknown);
    std::size_t pendingKeyCountLocked() const;

    mutable std::mutex mutex_;
    std::condition_variable cond_;

    KeyFunc key_func_;
    IKeyLister* known_objects_ = nullptr;

    std::deque<ObjectKey> queue_;
    std::map<ObjectKey, Deltas> items_;
    std::uint64_t sequence_counter_ = 0;
    bool closed_ = false;
};

} // namespace gsb::cp
