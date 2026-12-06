// cheney_gc.hpp - Embeddable C++17 generational Cheney semi-space copying GC
// with a slot-based remembered set (pure standard library).
//
// Integration contract:
//   * Every managed user object starts with a `cheney_gc::GcHeader` member.
//   * The embedder supplies a ScanFunction that enumerates every GC-pointer
//     field of an object through SlotVisitor::visit(Word* slot).  Slots are
//     addresses of pointer-sized fields; the library reads/writes them with
//     std::memcpy so no strict-aliasing assumptions are made.
//   * Root variables holding GC pointers are registered with addRoot(T*&).
//   * Every store of a young-generation pointer into an old-generation object
//     must go through GcHeap::writeField / writeBarrier so the remembered set
//     records the source slot.
//
// The young generation is two equal contiguous byte semi-spaces.  Minor GC
// is a zero-recursion Cheney breadth-first evacuation driven by the
// `scan`/`free` pair; a forwarding word is written in place in the original
// object header.  Objects that survive tenuring_threshold minor collections
// (or that do not fit in ToSpace) are promoted into the bump-allocated old
// generation.  Major GC first runs a minor scavenge and then mark-compacts the
// old generation, rebuilding the remembered set from the live object graph.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cheney_gc {

using Word = std::uintptr_t;

static_assert(sizeof(void*) == sizeof(Word),
              "cheney_gc requires a platform where uintptr_t matches void*");

constexpr std::size_t kSlotAlign = sizeof(Word);
constexpr std::uint32_t kHeaderMagic = 0x47434831u; // "GCH1"

inline std::size_t alignUp(std::size_t value, std::size_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

// User object header.  It is the first member of every managed object.
struct GcHeader {
    std::size_t size;        // Requested object size in bytes (header included).
    std::uint32_t type_tag;  // Embedder-defined type tag.
    std::uint16_t age;       // Number of minor GCs survived (saturated at 65535).
    std::uint16_t flags;     // See FLAG_* constants.
    std::uint32_t magic;     // kHeaderMagic for diagnostics.
    std::uint32_t reserved;
    Word forward;            // In-place forwarding pointer (0 == not forwarded).

    static constexpr std::uint16_t FLAG_OLD = 0x0001u;
};

// Callback implemented by the embedder: enumerate all pointer fields of `obj`.
class SlotVisitor {
public:
    virtual ~SlotVisitor() = default;
    virtual void visit(Word* slot) = 0;
};

using ScanFunction = void (*)(void* object, SlotVisitor& visitor);

struct Config {
    // Size in bytes of EACH young semi-space (From and To are equal).
    std::size_t young_semispace_bytes = 1u << 20; // 1 MiB
    // Size in bytes of the old generation region.
    std::size_t old_bytes = 1u << 20;               // 1 MiB
    // An object is promoted after surviving this many minor collections.
    std::uint32_t tenuring_threshold = 2;
    // Optional per-Minor-GC cap on bytes Cheney may compact into ToSpace.
    // 0 (default) means the full To semi-space.  A smaller budget models a
    // smaller survivor area and deterministically exercises premature
    // promotion when the live set exhausts the To budget.
    std::size_t cheney_to_evacuation_bytes = 0;
};

class GcHeap {
public:
    GcHeap(Config config, ScanFunction scan)
        : config_(config), scan_(scan) {
        if (scan_ == nullptr) {
            throw std::invalid_argument("GcHeap requires a non-null scan function");
        }
        if (config_.tenuring_threshold == 0u) {
            config_.tenuring_threshold = 1u;
        }
        config_.young_semispace_bytes =
            alignUp(std::max<std::size_t>(config_.young_semispace_bytes, 4096u),
                    kSlotAlign);
        config_.old_bytes =
            alignUp(std::max<std::size_t>(config_.old_bytes, 4096u), kSlotAlign);
        for (int i = 0; i < 2; ++i) {
            young_[static_cast<std::size_t>(i)].capacity_bytes =
                config_.young_semispace_bytes;
            young_[static_cast<std::size_t>(i)].storage.reset(
                new Word[config_.young_semispace_bytes / kSlotAlign]());
        }
        old_.capacity_bytes = config_.old_bytes;
        old_.storage.reset(new Word[config_.old_bytes / kSlotAlign]());
    }

    ~GcHeap() = default;

    GcHeap(const GcHeap&) = delete;
    GcHeap& operator=(const GcHeap&) = delete;

    // ---- Allocation -------------------------------------------------------

    // Allocate a managed object of `total_bytes` (usually sizeof(UserStruct),
    // which must begin with GcHeader).  Young-generation bump allocation with
    // automatic minor collection / old-generation fallback.
    void* allocate(std::size_t total_bytes, std::uint32_t type_tag = 0) {
        if (total_bytes == 0u) {
            throw std::invalid_argument("GcHeap::allocate: zero-sized object");
        }
        const std::size_t need = alignUp(total_bytes, kSlotAlign);
        if (need > config_.young_semispace_bytes) {
            return allocateOld(total_bytes, type_tag);
        }
        if (void* mem = youngBumpAlloc(need)) {
            initHeader(mem, total_bytes, type_tag, 0u);
            return mem;
        }
        minorCollect();
        if (void* mem = youngBumpAlloc(need)) {
            initHeader(mem, total_bytes, type_tag, 0u);
            return mem;
        }
        // Live young set fills the whole semi-space: park the object in old gen.
        return allocateOld(total_bytes, type_tag);
    }

    template <class T>
    T* allocate(std::uint32_t type_tag = 0) {
        return static_cast<T*>(allocate(sizeof(T), type_tag));
    }

    // Explicit old-generation allocation.  A full old region triggers a
    // mark-compact Major GC and retries.
    void* allocateOld(std::size_t total_bytes, std::uint32_t type_tag = 0) {
        if (total_bytes == 0u) {
            throw std::invalid_argument("GcHeap::allocateOld: zero-sized object");
        }
        const std::size_t need = alignUp(total_bytes, kSlotAlign);
        if (void* mem = oldBumpAlloc(need)) {
            initHeader(mem, total_bytes, type_tag, GcHeader::FLAG_OLD);
            return mem;
        }
        majorCollect();
        if (void* mem = oldBumpAlloc(need)) {
            initHeader(mem, total_bytes, type_tag, GcHeader::FLAG_OLD);
            return mem;
        }
        throw std::bad_alloc();
    }

    template <class T>
    T* allocateOld(std::uint32_t type_tag = 0) {
        return static_cast<T*>(allocateOld(sizeof(T), type_tag));
    }

    // ---- Root set ---------------------------------------------------------

    // Register a raw slot (address of a Word-sized variable holding a pointer).
    void addRoot(Word* slot) { roots_.insert(slot); }
    void removeRoot(Word* slot) { roots_.erase(slot); }

    // Convenience overload for a typed pointer variable: heap.addRoot(rootPtr).
    template <class T>
    void addRoot(T*& slot) {
        addRoot(reinterpret_cast<Word*>(std::addressof(slot)));
    }
    template <class T>
    void removeRoot(T*& slot) {
        removeRoot(reinterpret_cast<Word*>(std::addressof(slot)));
    }

    // ---- Write barrier / remembered set -----------------------------------

    // Perform `*slot = value` and maintain the remembered set.  `owner` is the
    // managed object that owns the slot (its header address).  Only stores into
    // old-generation owners require cross-generation tracking.
    void writeBarrier(void* owner, Word* slot, Word value) {
        storeWord(slot, value);
        if (owner == nullptr || !inOld(owner)) {
            return;
        }
        const Word slot_address = reinterpret_cast<Word>(slot);
        if (value != 0u && inYoungActive(reinterpret_cast<void*>(value))) {
            remembered_.insert(slot_address); // dedup by source slot
        } else {
            remembered_.erase(slot_address);
        }
    }

    // Typed write barrier: heap.writeField(oldObject, oldObject->child, newChild).
    template <class T>
    void writeField(T* owner, T*& field, T* value) {
        const Word bits = reinterpret_cast<Word>(static_cast<void*>(value));
        writeBarrier(static_cast<void*>(owner),
                     reinterpret_cast<Word*>(std::addressof(field)), bits);
    }

    // ---- Collection entry points -----------------------------------------

    // Fast generational scavenge: roots + remembered-set slots drive Cheney
    // evacuation of the active young semi-space; unrelated old objects are
    // never scanned.
    void minorCollect() { runMinor(); }

    // Full-heap collection: minor scavenge plus mark-compact of old gen.
    void majorCollect() { runMajor(); }

    // ---- Introspection / diagnostics --------------------------------------

    std::size_t rememberedSetSize() const { return remembered_.size(); }
    std::uint64_t minorGcCount() const { return minor_count_; }
    std::uint64_t majorGcCount() const { return major_count_; }
    std::uint64_t minorScannedObjectCount() const { return scanned_in_minor_; }
    std::uint64_t promotedObjectCount() const { return promoted_total_; }
    std::uint64_t compactedOldObjectCount() const { return compacted_total_; }
    std::size_t lastMinorPromotedCount() const { return last_minor_promoted_; }
    std::size_t youngUsedBytes() const { return young_[active_].top; }
    std::size_t oldUsedBytes() const { return old_.top; }
    std::uint32_t ageOf(const void* object) const {
        return static_cast<const GcHeader*>(object)->age;
    }
    std::uint32_t typeTagOf(const void* object) const {
        return static_cast<const GcHeader*>(object)->type_tag;
    }
    bool isYoung(const void* pointer) const { return inYoungActive(pointer); }
    bool isOld(const void* pointer) const { return inOld(pointer); }
    // True for pointers that currently designate a live-generation address.
    bool isLiveAddress(const void* pointer) const {
        return inYoungActive(pointer) || inOld(pointer);
    }
    // Diagnostic: 0 = active young semi-space, 1 = old generation,
    // 2 = inactive young semi-space (stale From), 3 = outside managed heap.
    int addressGeneration(const void* pointer) const {
        if (inYoungActive(pointer)) {
            return 0;
        }
        if (inOld(pointer)) {
            return 1;
        }
        if (inSpace(young_[active_ ^ 1u], pointer)) {
            return 2;
        }
        return 3;
    }
    // Read the in-place forwarding word of an (old-space-from-GC) object.
    Word forwardingOf(const void* object) const {
        return static_cast<const GcHeader*>(object)->forward;
    }

    // Count objects reachable by linear header walk of the active young space.
    std::size_t youngObjectCount() const {
        const Space& space = young_[active_];
        std::size_t count = 0;
        std::size_t offset = 0;
        while (offset < space.top) {
            const GcHeader* header = space.headerAt(offset);
            offset += alignUp(header->size, kSlotAlign);
            ++count;
        }
        return count;
    }

    // Count objects in the old bump region (valid after compaction).
    std::size_t oldObjectCount() const {
        std::size_t count = 0;
        std::size_t offset = 0;
        while (offset < old_.top) {
            const GcHeader* header = old_.headerAt(offset);
            offset += alignUp(header->size, kSlotAlign);
            ++count;
        }
        return count;
    }

private:
    struct Space {
        std::unique_ptr<Word[]> storage;
        std::size_t capacity_bytes = 0;
        std::size_t top = 0;   // Bump allocation frontier (offset).
        std::size_t scan = 0;  // Cheney scan frontier (offset in ToSpace).

        std::byte* base() const {
            return reinterpret_cast<std::byte*>(storage.get());
        }
        GcHeader* headerAt(std::size_t offset) const {
            return reinterpret_cast<GcHeader*>(base() + offset);
        }
        bool contains(const void* pointer) const {
            if (pointer == nullptr) {
                return false;
            }
            const Word address = reinterpret_cast<Word>(pointer);
            const Word base_address = reinterpret_cast<Word>(base());
            return address >= base_address &&
                   address < base_address + capacity_bytes;
        }
    };

    struct CompactMove {
        GcHeader* source;
        std::size_t size;
        std::size_t destination_offset;
    };

    Config config_;
    ScanFunction scan_;
    Space young_[2];
    Space old_;
    std::size_t active_ = 0; // Index of the mutator allocation semi-space.

    std::unordered_set<Word*> roots_;
    // Source slot addresses of old->young edges, deduplicated.
    std::unordered_set<Word> remembered_;
    // Promoted objects awaiting Cheney-style scanning (explicit work list).
    std::vector<GcHeader*> promoted_queue_;

    std::uint64_t minor_count_ = 0;
    std::uint64_t major_count_ = 0;
    std::uint64_t scanned_in_minor_ = 0;
    std::uint64_t promoted_total_ = 0;
    std::uint64_t compacted_total_ = 0;
    std::size_t last_minor_promoted_ = 0;
    bool in_minor_ = false;

    static Word loadWord(const Word* slot) {
        Word value = 0;
        std::memcpy(&value, slot, sizeof(Word));
        return value;
    }
    static void storeWord(Word* slot, Word value) {
        std::memcpy(slot, &value, sizeof(Word));
    }

    bool inSpace(const Space& space, const void* pointer) const {
        return space.contains(pointer);
    }
    bool inYoungActive(const void* pointer) const {
        return inSpace(young_[active_], pointer);
    }
    bool inOld(const void* pointer) const { return inSpace(old_, pointer); }

    void initHeader(void* memory, std::size_t bytes, std::uint32_t tag,
                    std::uint16_t flags) {
        auto* header = static_cast<GcHeader*>(memory);
        header->size = bytes;
        header->type_tag = tag;
        header->age = 0;
        header->flags = flags;
        header->magic = kHeaderMagic;
        header->reserved = 0;
        header->forward = 0;
    }

    void* youngBumpAlloc(std::size_t need) {
        Space& space = young_[active_];
        if (need > space.capacity_bytes - space.top) {
            return nullptr;
        }
        void* memory = space.base() + space.top;
        space.top += need;
        return memory;
    }

    void* oldBumpAlloc(std::size_t need) {
        if (need > old_.capacity_bytes - old_.top) {
            return nullptr;
        }
        void* memory = old_.base() + old_.top;
        old_.top += need;
        return memory;
    }

    // Evacuate the object referenced by `slot`.  Shared objects are resolved
    // through the in-place forwarding word.  Age/threshold and ToSpace room
    // decide young copy vs. promotion to old.  When `owner_is_old` is set
    // (the slot belongs to a freshly promoted old object being scanned), the
    // remembered set is updated for that source slot.
    void evacuateSlot(Word* slot, bool owner_is_old) {
        const Word pointed = loadWord(slot);
        if (pointed == 0u) {
            return;
        }
        auto* old_header =
            reinterpret_cast<GcHeader*>(pointed);
        Space& from = young_[active_];
        Space& to = young_[active_ ^ 1u];

        // Outside FromSpace: old-gen pointer or an already-moved To address.
        if (!from.contains(old_header)) {
            return;
        }
        if (old_header->forward != 0u) {
            const Word forwarded = old_header->forward;
            storeWord(slot, forwarded);
            if (owner_is_old) {
                const Word slot_address = reinterpret_cast<Word>(slot);
                if (inOld(reinterpret_cast<void*>(forwarded))) {
                    remembered_.erase(slot_address);
                } else {
                    remembered_.insert(slot_address);
                }
            }
            return;
        }

        const std::size_t need = alignUp(old_header->size, kSlotAlign);
        const std::uint32_t next_age =
            static_cast<std::uint32_t>(old_header->age) + 1u;
        const bool aged_out = next_age >= config_.tenuring_threshold;
        const std::size_t to_budget =
            config_.cheney_to_evacuation_bytes == 0u
                ? to.capacity_bytes
                : std::min(config_.cheney_to_evacuation_bytes,
                           to.capacity_bytes);
        const bool to_has_room = (to.top + need <= to_budget);
        const bool premature_promotion = !to_has_room;

        void* destination = nullptr;
        bool promoted = false;
        if (aged_out || premature_promotion) {
            destination = oldBumpAlloc(need);
            if (destination != nullptr) {
                promoted = true;
            }
        }

        if (!promoted) {
            if (!to_has_room) {
                // Old generation also has no room: caller must run Major GC.
                throw std::bad_alloc();
            }
            destination = to.base() + to.top;
            to.top += need;
        }

        std::memcpy(destination, old_header, need);
        auto* new_header = static_cast<GcHeader*>(destination);
        new_header->age = static_cast<std::uint16_t>(
            std::min<std::uint32_t>(next_age, 65535u));
        new_header->forward = 0;
        if (promoted) {
            new_header->flags = static_cast<std::uint16_t>(
                new_header->flags | GcHeader::FLAG_OLD);
            promoted_queue_.push_back(new_header);
            ++promoted_total_;
            ++last_minor_promoted_;
        } else {
            new_header->flags = static_cast<std::uint16_t>(
                new_header->flags & ~GcHeader::FLAG_OLD);
        }

        const Word destination_address = reinterpret_cast<Word>(destination);
        old_header->forward = destination_address; // in-place forwarding
        storeWord(slot, destination_address);

        if (owner_is_old) {
            const Word slot_address = reinterpret_cast<Word>(slot);
            if (promoted) {
                remembered_.erase(slot_address); // old -> old now
            } else {
                remembered_.insert(slot_address); // old -> young cross edge
            }
        }
    }

    void runMinor() {
        if (in_minor_) {
            return;
        }
        in_minor_ = true;
        try {
            ++minor_count_;
            last_minor_promoted_ = 0;
            promoted_queue_.clear();

            Space& to = young_[active_ ^ 1u];
            to.top = 0;
            to.scan = 0;

            struct EvacuateVisitor final : SlotVisitor {
                GcHeap& heap;
                bool owner_is_old = false;
                explicit EvacuateVisitor(GcHeap& h) : heap(h) {}
                void visit(Word* slot) override {
                    heap.evacuateSlot(slot, owner_is_old);
                }
            };
            EvacuateVisitor visitor{*this};

            // 1) Strong roots.
            for (Word* root_slot : roots_) {
                evacuateSlot(root_slot, false);
            }

            // 2) Remembered-set slots are cross-generation roots for Minor.
            std::vector<Word> rs_snapshot(remembered_.begin(),
                                         remembered_.end());
            for (Word slot_address : rs_snapshot) {
                auto* slot = reinterpret_cast<Word*>(slot_address);
                evacuateSlot(slot, false);
            }

            // 3) Cheney BFS over ToSpace, interleaved with the explicit queue
            //    of promoted old objects that also need their slots scanned.
            while (to.scan < to.top || !promoted_queue_.empty()) {
                while (to.scan < to.top) {
                    GcHeader* object = to.headerAt(to.scan);
                    const std::size_t size =
                        alignUp(object->size, kSlotAlign);
                    visitor.owner_is_old = false;
                    scan_(object, visitor);
                    to.scan += size;
                    ++scanned_in_minor_;
                }
                while (!promoted_queue_.empty()) {
                    GcHeader* object = promoted_queue_.back();
                    promoted_queue_.pop_back();
                    visitor.owner_is_old = true;
                    scan_(object, visitor);
                    ++scanned_in_minor_;
                }
            }

            // 4) Flip semi-spaces: filled To becomes the allocation active space.
            active_ ^= 1u;

            // 5) Prune remembered entries whose target was promoted to old
            //    (or otherwise no longer lives in the active young space).
            for (auto it = remembered_.begin(); it != remembered_.end();) {
                auto* slot = reinterpret_cast<Word*>(*it);
                const Word target = loadWord(slot);
                const bool still_young =
                    target != 0u &&
                    inYoungActive(reinterpret_cast<void*>(target));
                if (still_young) {
                    ++it;
                } else {
                    it = remembered_.erase(it);
                }
            }
        } catch (...) {
            in_minor_ = false;
            throw;
        }
        in_minor_ = false;
    }

    // Mark one address during Major marking.  Returns the header if it was
    // newly marked (caller pushes it), nullptr otherwise.
    GcHeader* markMajorAddress(Word address,
                               std::vector<unsigned char>& old_mark,
                               std::vector<unsigned char>& young_mark) {
        auto* header =
            reinterpret_cast<GcHeader*>(address);
        if (inOld(header)) {
            const Word base = reinterpret_cast<Word>(old_.base());
            const std::size_t index =
                static_cast<std::size_t>((address - base) / kSlotAlign);
            if (old_mark[index] != 0u) {
                return nullptr;
            }
            old_mark[index] = 1u;
            return header;
        }
        if (inYoungActive(header)) {
            const Space& young = young_[active_];
            const Word base = reinterpret_cast<Word>(young.base());
            const std::size_t index =
                static_cast<std::size_t>((address - base) / kSlotAlign);
            if (young_mark[index] != 0u) {
                return nullptr;
            }
            young_mark[index] = 1u;
            return header;
        }
        return nullptr;
    }

    void resolveOldSlot(Word* slot) {
        const Word pointed = loadWord(slot);
        if (pointed == 0u) {
            return;
        }
        auto* header =
            reinterpret_cast<GcHeader*>(pointed);
        if (inOld(header) && header->forward != 0u) {
            storeWord(slot, header->forward);
        }
    }

    void runMajor() {
        ++major_count_;

        // Normal scavenge first: young is compacted into the active semi and
        // the remembered set is up to date; age/space promotions land in old.
        runMinor();

        // ---- Mark reachable old objects (traverse young to find old edges) -
        std::vector<unsigned char> old_mark(old_.capacity_bytes / kSlotAlign,
                                            0u);
        const Space& active_young = young_[active_];
        std::vector<unsigned char> young_mark(
            active_young.capacity_bytes / kSlotAlign, 0u);
        std::vector<GcHeader*> work_stack;

        struct MarkVisitor final : SlotVisitor {
            GcHeap& heap;
            std::vector<unsigned char>& old_mark;
            std::vector<unsigned char>& young_mark;
            std::vector<GcHeader*>& work_stack;
            MarkVisitor(GcHeap& h, std::vector<unsigned char>& om,
                        std::vector<unsigned char>& ym,
                        std::vector<GcHeader*>& stack)
                : heap(h), old_mark(om), young_mark(ym), work_stack(stack) {}
            void visit(Word* slot) override {
                const Word pointed = loadWord(slot);
                if (pointed == 0u) {
                    return;
                }
                if (GcHeader* header =
                        heap.markMajorAddress(pointed, old_mark, young_mark)) {
                    work_stack.push_back(header);
                }
            }
        };
        MarkVisitor marker{*this, old_mark, young_mark, work_stack};
        for (Word* root_slot : roots_) {
            const Word pointed = loadWord(root_slot);
            if (pointed != 0u) {
                if (GcHeader* header =
                        markMajorAddress(pointed, old_mark, young_mark)) {
                    work_stack.push_back(header);
                }
            }
        }

        while (!work_stack.empty()) {
            GcHeader* object = work_stack.back();
            work_stack.pop_back();
            scan_(object, marker);
        }

        // ---- Plan compacted positions for live old objects ------------------
        std::vector<CompactMove> moves;
        std::size_t compacted_end = 0;
        std::size_t offset = 0;
        while (offset < old_.top) {
            GcHeader* header = old_.headerAt(offset);
            const std::size_t size = alignUp(header->size, kSlotAlign);
            if (old_mark[offset / kSlotAlign] != 0u) {
                const std::size_t destination_offset = compacted_end;
                header->forward =
                    reinterpret_cast<Word>(old_.base() + destination_offset);
                moves.push_back({header, size, destination_offset});
                compacted_end += size;
            }
            offset += size;
        }

        // ---- Rewrite every pointer to moved old objects -------------------
        struct ResolveVisitor final : SlotVisitor {
            GcHeap& heap;
            explicit ResolveVisitor(GcHeap& h) : heap(h) {}
            void visit(Word* slot) override { heap.resolveOldSlot(slot); }
        };
        ResolveVisitor resolver{*this};
        for (Word* root_slot : roots_) {
            resolveOldSlot(root_slot);
        }
        for (const CompactMove& move : moves) {
            scan_(move.source, resolver);
        }
        std::size_t young_offset = 0;
        while (young_offset < active_young.top) {
            GcHeader* young_object = active_young.headerAt(young_offset);
            scan_(young_object, resolver);
            young_offset += alignUp(young_object->size, kSlotAlign);
        }

        // ---- Copy live old objects to their compacted homes ----------------
        for (const CompactMove& move : moves) {
            void* destination = old_.base() + move.destination_offset;
            std::memmove(destination, move.source, move.size);
            static_cast<GcHeader*>(destination)->forward = 0;
        }
        old_.top = compacted_end;
        compacted_total_ += static_cast<std::uint64_t>(moves.size());

        // ---- Rebuild the remembered set from the compacted live graph ------
        remembered_.clear();
        struct RememberedSetBuildVisitor final : SlotVisitor {
            GcHeap& heap;
            explicit RememberedSetBuildVisitor(GcHeap& h) : heap(h) {}
            void visit(Word* slot) override {
                const Word target = loadWord(slot);
                if (target != 0u &&
                    heap.inYoungActive(reinterpret_cast<void*>(target))) {
                    heap.remembered_.insert(reinterpret_cast<Word>(slot));
                }
            }
        };
        RememberedSetBuildVisitor rs_builder{*this};
        std::size_t old_offset = 0;
        while (old_offset < old_.top) {
            GcHeader* old_object = old_.headerAt(old_offset);
            scan_(old_object, rs_builder);
            old_offset += alignUp(old_object->size, kSlotAlign);
        }
    }
};

} // namespace cheney_gc
