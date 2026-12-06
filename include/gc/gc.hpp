// SPDX-License-Identifier: MIT
//
// gc/gc.hpp - Embeddable C++17 tri-color incremental mark-sweep GC with
//              SATB (Snapshot-At-The-Beginning) write barriers.
//
// The library is dependency-free. A managed object derives from gc::GcObject
// and describes its strong references by implementing gcScan(gc::Scanner&).
// All pointer stores into managed slots must go through GC::store /
// GC::writeRoot so the SATB barrier can record the overwritten old pointer.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

namespace gc {

// Tri-color marking state of a managed object.
enum class Color : std::uint8_t {
    White = 0, // Unvisited / not marked in the current cycle.
    Gray  = 1, // Marked, but its outgoing references have not been scanned.
    Black = 2  // Marked and all outgoing references have been scanned.
};

// Explicit incremental state machine:
//   IDLE -> MARK_ROOTS -> MARK_INCREMENTAL -> REMARK ->
//   SWEEP_INCREMENTAL -> IDLE
enum class Phase : std::uint8_t {
    Idle = 0,
    MarkRoots = 1,
    MarkIncremental = 2,
    Remark = 3,
    SweepIncremental = 4
};

struct GcStats {
    std::uint64_t cyclesStarted = 0;
    std::uint64_t cyclesCompleted = 0;
    std::uint64_t steps = 0;
    std::uint64_t objectsAllocated = 0;
    std::uint64_t objectsFreed = 0;
    std::uint64_t bytesAllocated = 0;
    std::uint64_t bytesFreed = 0;
    std::uint64_t objectsScanned = 0;
    std::uint64_t grayPushes = 0;
    std::uint64_t barrierCalls = 0;
    std::uint64_t satbOldRecords = 0;
    std::uint64_t weakCleared = 0;
};

class GcObject;

// Reflection scanning interface. Object implementations call visit() for
// every strongly referenced managed object, including edges that form
// arbitrary cycles (the mark worklist breaks cycles naturally).
class Scanner {
public:
    virtual ~Scanner() = default;

    // Report one strong reference (may be null; the marker guards anyway).
    virtual void ref(GcObject* target) = 0;

    // Typed convenience used by GcObject::gcScan implementations.
    template <class T>
    void visit(T* target) {
        static_assert(std::is_base_of<GcObject, T>::value,
                      "visited pointer type must derive from gc::GcObject");
        ref(static_cast<GcObject*>(target));
    }
};

// Managed heap object header / base class. The header metadata (color, size,
// identity and intrusive heap link) lives in this subobject; the GC owns the
// storage created by GC::allocate and reclaims it during sweeping.
class GcObject {
public:
    virtual ~GcObject() = default;

    GcObject(const GcObject&) = delete;
    GcObject& operator=(const GcObject&) = delete;

    // Reflect all strong references held by this object.
    virtual void gcScan(Scanner& scanner) = 0;

    Color gcColor() const noexcept { return color_; }
    std::size_t gcSize() const noexcept { return size_; }
    std::uint64_t gcId() const noexcept { return id_; }
    GcObject* gcHeapNext() const noexcept { return heapNext_; }

protected:
    GcObject() = default;

private:
    friend class GC;

    Color color_ = Color::White;
    std::size_t size_ = 0;
    std::uint64_t id_ = 0;
    GcObject* heapNext_ = nullptr; // Intrusive singly-linked heap list.
};

// A registered strong root slot: the GC dereferences `value` while scanning
// roots. Embedders register addresses of VM stack slots / global handles.
struct RootSlot {
    GcObject* value = nullptr;
};

// Entry in the weak reference table. The GC clears `target` at REMARK when
// the referent is white (unmarked = dead in this cycle).
struct WeakEntry {
    GcObject* target = nullptr;
    bool removed = false;
};

class GC {
public:
    GC();
    ~GC();

    GC(const GC&) = delete;
    GC& operator=(const GC&) = delete;

    // Allocate a managed object of type T (must derive from GcObject) and
    // construct it with the given arguments. The returned pointer is owned by
    // the GC and must never be deleted by the caller.
    template <class T, class... Args>
    T* allocate(Args&&... args) {
        static_assert(std::is_base_of<GcObject, T>::value,
                      "GC::allocate requires T to derive from gc::GcObject");
        T* object = new T(std::forward<Args>(args)...);
        registerObject(static_cast<GcObject*>(object), sizeof(T));
        return object;
    }

    // Barrier-protected store into a managed pointer slot (object field or
    // container element). This is THE required write path: before the slot is
    // overwritten the SATB barrier records the old snapshot pointer.
    template <class T>
    void store(T*& slot, T* newValue) {
        static_assert(std::is_base_of<GcObject, T>::value,
                      "GC::store requires a slot of a gc::GcObject-derived type");
        GcObject* oldValue = slot;
        writeBarrier(oldValue, static_cast<GcObject*>(newValue));
        slot = newValue;
    }

    // Strong root slot management.
    void registerRootSlot(RootSlot* slot);
    void unregisterRootSlot(RootSlot* slot);
    void writeRoot(RootSlot& slot, GcObject* newValue);

    // Weak reference table.
    WeakEntry* addWeak(GcObject* target);
    void removeWeak(WeakEntry* entry);

    // Drive the incremental state machine. `budget` is the maximum number of
    // work items (objects scanned / root slots / weak entries / swept nodes)
    // processed by this call. Returns true once the machine is back to IDLE.
    // The mutator may run arbitrary barrier-protected stores between calls.
    bool step(std::size_t budget);

    // Run a complete cycle without mutator interleaving (large budget).
    // Starts a new cycle from IDLE if needed.
    void collect();

    // Explicitly start a cycle (IDLE -> MARK_ROOTS). Colors of all heap
    // objects are reset to white as cycle bookkeeping.
    void beginCycle();

    Phase phase() const noexcept { return phase_; }
    const GcStats& stats() const noexcept { return stats_; }
    std::size_t liveObjectCount() const noexcept { return liveObjects_; }
    std::size_t liveBytes() const noexcept { return liveBytes_; }

    // True if `object` is currently linked in the managed heap list.
    bool contains(const GcObject* object) const;

    // Iterate every currently allocated object (quiescent use recommended).
    template <class Fn>
    void forEachObject(Fn fn) const {
        for (GcObject* object = heapHead_; object != nullptr;
             object = object->heapNext_) {
            fn(object);
        }
    }

    const std::vector<GcObject*>& grayWorklist() const noexcept {
        return grayStack_;
    }
    std::size_t rootSlotCount() const noexcept { return rootSlots_.size(); }
    RootSlot* rootSlotAt(std::size_t index) const;

    // Internal marking primitive: white -> gray and enqueue for scanning.
    void markGray(GcObject* object);

    // When enabled (default) the store barrier also grays the NEW value,
    // closing the current-graph fixpoint under arbitrary cooperative
    // interleaving (including weak-ref resurrection). The SATB old-value
    // recording always runs and remains the snapshot mechanism.
    void setClosureMarkNew(bool enabled) noexcept { markNewTarget_ = enabled; }
    bool closureMarkNew() const noexcept { return markNewTarget_; }

    // Enable/disable the SATB old-value recording (default enabled). The
    // switch is intended for barrier experiments and tests.
    void setSatbEnabled(bool enabled) noexcept { satbEnabled_ = enabled; }
    bool satbEnabled() const noexcept { return satbEnabled_; }

private:
    void registerObject(GcObject* object, std::size_t size);
    void writeBarrier(GcObject* oldValue, GcObject* newValue);

    std::vector<RootSlot*> rootSlots_;
    std::vector<std::unique_ptr<WeakEntry>> weakEntries_;
    std::vector<GcObject*> grayStack_;

    GcObject* heapHead_ = nullptr;
    // Address of the last link in the heap list (either &heapHead_ or the
    // heapNext_ member of the tail object), used for O(1) appends and for
    // correct tail updates during incremental sweeping.
    GcObject** heapTailLink_ = &heapHead_;
    GcObject** sweepCursor_ = nullptr;

    std::size_t rootCursor_ = 0;
    std::size_t weakCursor_ = 0;
    Phase phase_ = Phase::Idle;

    GcStats stats_;
    std::size_t liveObjects_ = 0;
    std::size_t liveBytes_ = 0;
    std::uint64_t nextObjectId_ = 1;
    bool markNewTarget_ = true;
    bool satbEnabled_ = true;
};

// RAII strong root handle. The slot address is registered for the lifetime
// of the Root. Roots are non-movable so the registered address stays stable.
template <class T>
class Root {
public:
    explicit Root(GC& gc, T* initial = nullptr) : gc_(&gc) {
        slot_.value = static_cast<GcObject*>(initial);
        gc_->registerRootSlot(&slot_);
    }

    ~Root() { gc_->unregisterRootSlot(&slot_); }

    Root(const Root&) = delete;
    Root& operator=(const Root&) = delete;
    Root(Root&&) = delete;
    Root& operator=(Root&&) = delete;

    T* get() const noexcept { return static_cast<T*>(slot_.value); }
    T* operator->() const noexcept { return get(); }
    T& operator*() const { return *get(); }

    void reset(T* value = nullptr) {
        gc_->writeRoot(slot_, static_cast<GcObject*>(value));
    }

    Root& operator=(T* value) {
        reset(value);
        return *this;
    }

private:
    GC* gc_;
    RootSlot slot_;
};

// RAII weak reference. get() returns nullptr once the referent has been
// reclaimed and the weak table entry was cleared at REMARK.
template <class T>
class WeakRef {
public:
    WeakRef() = default;

    WeakRef(GC& gc, T* target) : gc_(&gc) {
        entry_ = gc_->addWeak(static_cast<GcObject*>(target));
    }

    ~WeakRef() {
        if (entry_ != nullptr) {
            gc_->removeWeak(entry_);
        }
    }

    WeakRef(const WeakRef&) = delete;
    WeakRef& operator=(const WeakRef&) = delete;

    WeakRef(WeakRef&& other) noexcept
        : gc_(other.gc_), entry_(other.entry_) {
        other.gc_ = nullptr;
        other.entry_ = nullptr;
    }

    WeakRef& operator=(WeakRef&& other) noexcept {
        if (this != &other) {
            if (entry_ != nullptr) {
                gc_->removeWeak(entry_);
            }
            gc_ = other.gc_;
            entry_ = other.entry_;
            other.gc_ = nullptr;
            other.entry_ = nullptr;
        }
        return *this;
    }

    T* get() const noexcept {
        return entry_ == nullptr ? nullptr
                                 : static_cast<T*>(entry_->target);
    }

    explicit operator bool() const noexcept { return get() != nullptr; }

    void reset(T* target = nullptr) {
        if (entry_ != nullptr) {
            gc_->removeWeak(entry_);
            entry_ = nullptr;
        }
        if (target != nullptr) {
            entry_ = gc_->addWeak(static_cast<GcObject*>(target));
        }
    }

private:
    GC* gc_ = nullptr;
    WeakEntry* entry_ = nullptr;
};

// Weak key -> strong value table. Keys are held weakly: when a key dies the
// GC clears its weak entry and prune() removes the mapping (unregistering the
// strong value root). While the key is alive the value is kept strongly
// reachable through an internal registered root slot, matching WeakMap
// semantics used by script runtimes.
template <class K, class V>
class WeakMap {
public:
    explicit WeakMap(GC& gc) : gc_(gc) {}

    ~WeakMap() {
        for (const auto& entry : entries_) {
            gc_.unregisterRootSlot(&entry->valueSlot);
            gc_.removeWeak(entry->keyWeak);
        }
    }

    WeakMap(const WeakMap&) = delete;
    WeakMap& operator=(const WeakMap&) = delete;

    void put(K* key, V* value) {
        GcObject* keyObject = static_cast<GcObject*>(key);
        GcObject* valueObject = static_cast<GcObject*>(value);
        for (const auto& entry : entries_) {
            if (entry->keyWeak->target == keyObject) {
                gc_.writeRoot(entry->valueSlot, valueObject);
                return;
            }
        }
        auto entry = std::make_unique<Entry>();
        entry->keyWeak = gc_.addWeak(keyObject);
        gc_.registerRootSlot(&entry->valueSlot);
        gc_.writeRoot(entry->valueSlot, valueObject);
        entries_.push_back(std::move(entry));
    }

    V* get(K* key) const {
        GcObject* keyObject = static_cast<GcObject*>(key);
        for (const auto& entry : entries_) {
            if (entry->keyWeak->target == keyObject) {
                return static_cast<V*>(entry->valueSlot.value);
            }
        }
        return nullptr;
    }

    void erase(K* key) {
        GcObject* keyObject = static_cast<GcObject*>(key);
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if ((*it)->keyWeak->target == keyObject) {
                gc_.unregisterRootSlot(&(*it)->valueSlot);
                gc_.removeWeak((*it)->keyWeak);
                entries_.erase(it);
                return;
            }
        }
    }

    // Remove mappings whose weak key was cleared by the GC. Call after a
    // completed cycle (typically once per cycle).
    void prune() {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if ((*it)->keyWeak->target == nullptr) {
                gc_.unregisterRootSlot(&(*it)->valueSlot);
                gc_.removeWeak((*it)->keyWeak);
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::size_t size() const noexcept { return entries_.size(); }

private:
    struct Entry {
        WeakEntry* keyWeak = nullptr;
        RootSlot valueSlot;
    };

    GC& gc_;
    std::vector<std::unique_ptr<Entry>> entries_;
};

} // namespace gc
