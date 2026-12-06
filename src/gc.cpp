// gc/gc.cpp - Implementation of the incremental tri-color mark-sweep GC.

#include "gc/gc.hpp"

#include <limits>
#include <new>

namespace gc {

namespace {

// Scanner used by the incremental marker: every reported reference is
// grayed (white -> gray and pushed onto the mark worklist).
class MarkScanner : public Scanner {
public:
    explicit MarkScanner(GC& gc) : gc_(gc) {}

    void ref(GcObject* target) override { gc_.markGray(target); }

private:
    GC& gc_;
};

bool markingActive(Phase phase) noexcept {
    return phase == Phase::MarkRoots ||
           phase == Phase::MarkIncremental ||
           phase == Phase::Remark;
}

} // namespace

GC::GC() = default;

GC::~GC() {
    // The GC owns every allocated object; release the whole heap so that
    // embedders (and leak sanitizers) see no leftover managed storage.
    for (GcObject* object = heapHead_; object != nullptr;) {
        GcObject* next = object->gcHeapNext();
        delete object;
        object = next;
    }
    heapHead_ = nullptr;
    heapTailLink_ = &heapHead_;
}

void GC::registerRootSlot(RootSlot* slot) {
    if (slot == nullptr) {
        return;
    }
    rootSlots_.push_back(slot);
}

void GC::unregisterRootSlot(RootSlot* slot) {
    for (auto it = rootSlots_.begin(); it != rootSlots_.end(); ++it) {
        if (*it == slot) {
            rootSlots_.erase(it);
            return;
        }
    }
}

RootSlot* GC::rootSlotAt(std::size_t index) const {
    return index < rootSlots_.size() ? rootSlots_[index] : nullptr;
}

void GC::writeRoot(RootSlot& slot, GcObject* newValue) {
    writeBarrier(slot.value, newValue);
    slot.value = newValue;
}

WeakEntry* GC::addWeak(GcObject* target) {
    auto entry = std::make_unique<WeakEntry>();
    entry->target = target;
    WeakEntry* raw = entry.get();
    weakEntries_.push_back(std::move(entry));
    return raw;
}

void GC::removeWeak(WeakEntry* entry) {
    if (entry == nullptr) {
        return;
    }
    // Entries are owned by the vector (stable addresses via unique_ptr);
    // tombstone them and let the REMARK cursor skip them.
    entry->removed = true;
    entry->target = nullptr;
}

void GC::markGray(GcObject* object) {
    if (object == nullptr || object->color_ != Color::White) {
        return;
    }
    object->color_ = Color::Gray;
    grayStack_.push_back(object);
    ++stats_.grayPushes;
}

void GC::writeBarrier(GcObject* oldValue, GcObject* newValue) {
    if (!markingActive(phase_)) {
        return;
    }
    ++stats_.barrierCalls;

    // SATB (Snapshot-At-The-Beginning) deletion barrier: preserve the
    // pre-overwrite reference by forcing the old object gray and pushing it
    // onto the mark stack. Its whole reachable subgraph is then traced even
    // though the overwriting edge no longer leads to it in the current graph.
    if (satbEnabled_ && oldValue != nullptr) {
        ++stats_.satbOldRecords;
        markGray(oldValue);
    }

    // Closure reinforcement for cooperative interleaving: also enqueue the
    // new value so a store into an already-black slot (or a weak-ref
    // resurrection observed mid-cycle) cannot leave a white target
    // unreachable by the marker. This is conservative (may retain floating
    // garbage for one cycle) and never weakens the SATB guarantee.
    if (markNewTarget_ && newValue != nullptr) {
        markGray(newValue);
    }
}

void GC::registerObject(GcObject* object, std::size_t size) {
    object->color_ = Color::White;
    object->size_ = size;
    object->id_ = nextObjectId_++;
    object->heapNext_ = nullptr;

    // Append to the intrusive heap list.
    *heapTailLink_ = object;
    heapTailLink_ = &object->heapNext_;

    ++liveObjects_;
    liveBytes_ += size;
    ++stats_.objectsAllocated;
    stats_.bytesAllocated += static_cast<std::uint64_t>(size);

    // Allocation color protocol:
    //  - During marking: allocate GRAY and enqueue immediately so the new
    //    object's outgoing references are scanned in this cycle.
    //  - During incremental sweep: allocate BLACK. Sweep only reclaims
    //    WHITE objects, so a sweep-phase allocation can never be mistakenly
    //    freed by the in-flight sweep cursor.
    //  - While IDLE: WHITE; the next cycle marks it from the roots.
    if (markingActive(phase_)) {
        object->color_ = Color::Gray;
        grayStack_.push_back(object);
        ++stats_.grayPushes;
    } else if (phase_ == Phase::SweepIncremental) {
        object->color_ = Color::Black;
    }
}

bool GC::contains(const GcObject* object) const {
    if (object == nullptr) {
        return false;
    }
    for (const GcObject* current = heapHead_; current != nullptr;
         current = current->heapNext_) {
        if (current == object) {
            return true;
        }
    }
    return false;
}

void GC::beginCycle() {
    if (phase_ != Phase::Idle) {
        return;
    }

    ++stats_.cyclesStarted;
    grayStack_.clear();
    rootCursor_ = 0;
    weakCursor_ = 0;
    sweepCursor_ = nullptr;

    // Cycle bookkeeping: every surviving object from the previous cycle is
    // black; reset the whole heap to white for the new snapshot mark.
    for (GcObject* object = heapHead_; object != nullptr;
         object = object->heapNext_) {
        object->color_ = Color::White;
    }

    phase_ = Phase::MarkRoots;
}

void GC::collect() {
    if (phase_ == Phase::Idle) {
        beginCycle();
    }
    step(std::numeric_limits<std::size_t>::max());
}

bool GC::step(std::size_t budget) {
    ++stats_.steps;
    std::size_t remaining = budget;

    while (remaining > 0 && phase_ != Phase::Idle) {
        switch (phase_) {
        case Phase::MarkRoots: {
            if (rootCursor_ >= rootSlots_.size()) {
                phase_ = Phase::MarkIncremental;
                continue;
            }
            --remaining;
            RootSlot* slot = rootSlots_[rootCursor_++];
            if (slot->value != nullptr) {
                markGray(slot->value);
            }
            break;
        }

        case Phase::MarkIncremental: {
            if (grayStack_.empty()) {
                phase_ = Phase::Remark;
                continue;
            }
            --remaining;
            GcObject* object = grayStack_.back();
            grayStack_.pop_back();

            // Gray -> black only after its scan has been fully reflected;
            // one work item is one complete object scan.
            object->color_ = Color::Black;
            MarkScanner scanner(*this);
            object->gcScan(scanner);
            ++stats_.objectsScanned;
            break;
        }

        case Phase::Remark: {
            // Mutator barriers may have pushed fresh gray work between steps;
            // close the mark fixpoint before finalizing weak references.
            if (!grayStack_.empty()) {
                --remaining;
                GcObject* object = grayStack_.back();
                grayStack_.pop_back();
                object->color_ = Color::Black;
                MarkScanner scanner(*this);
                object->gcScan(scanner);
                ++stats_.objectsScanned;
                break;
            }

            if (weakCursor_ >= weakEntries_.size()) {
                // Mark closure is complete: colors are final. Begin the
                // budgeted sweep over the intrusive heap list.
                sweepCursor_ = &heapHead_;
                phase_ = Phase::SweepIncremental;
                continue;
            }

            --remaining;
            WeakEntry* entry = weakEntries_[weakCursor_++].get();
            if (!entry->removed && entry->target != nullptr &&
                entry->target->color_ == Color::White) {
                // Dead referent: auto-clear the weak slot (WeakRef::get
                // subsequently returns null).
                entry->target = nullptr;
                ++stats_.weakCleared;
            }
            break;
        }

        case Phase::SweepIncremental: {
            if (sweepCursor_ == nullptr || *sweepCursor_ == nullptr) {
                phase_ = Phase::Idle;
                ++stats_.cyclesCompleted;
                return true;
            }

            --remaining;
            GcObject* current = *sweepCursor_;
            GcObject* next = current->heapNext_;

            if (current->color_ == Color::White) {
                // Dead object: unlink and destroy. Read metadata before the
                // virtual destructor / deallocation.
                std::size_t size = current->gcSize();
                *sweepCursor_ = next;
                if (next == nullptr) {
                    // The swept node was the tail; the tail link pointer must
                    // now alias the link slot we just nulled, otherwise a
                    // later allocation would write through a freed node.
                    heapTailLink_ = sweepCursor_;
                }
                delete current;

                --liveObjects_;
                liveBytes_ -= size;
                ++stats_.objectsFreed;
                stats_.bytesFreed += static_cast<std::uint64_t>(size);
            } else {
                // Survivor: advance the cursor to this node's own next link.
                sweepCursor_ = &current->heapNext_;
            }
            break;
        }

        case Phase::Idle:
            break;
        }
    }

    return phase_ == Phase::Idle;
}

} // namespace gc
