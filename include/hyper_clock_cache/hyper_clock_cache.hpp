#ifndef HCC_HYPER_CLOCK_CACHE_HPP
#define HCC_HYPER_CLOCK_CACHE_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hcc {

class ClockMeta {
public:
    enum State : uint8_t {
        kEmpty = 0,
        kUnderConstruction = 1,
        kOccupied = 2,
        kEvicted = 3
    };

    static constexpr unsigned kStateBits = 2;
    static constexpr unsigned kRefcountBits = 22;
    static constexpr unsigned kHitCountBits = 10;
    static constexpr unsigned kDisplacementBits = 30;

    static constexpr unsigned kStateShift = 0;
    static constexpr unsigned kRefcountShift = kStateShift + kStateBits;
    static constexpr unsigned kHitCountShift = kRefcountShift + kRefcountBits;
    static constexpr unsigned kDisplacementShift = kHitCountShift + kHitCountBits;

    static constexpr uint64_t kStateMask = (1ULL << kStateBits) - 1ULL;
    static constexpr uint64_t kRefcountMask = (1ULL << kRefcountBits) - 1ULL;
    static constexpr uint64_t kHitCountMask = (1ULL << kHitCountBits) - 1ULL;
    static constexpr uint64_t kDisplacementMask = (1ULL << kDisplacementBits) - 1ULL;

    static constexpr uint32_t kMaxRefcount = static_cast<uint32_t>(kRefcountMask);
    static constexpr uint32_t kMaxHitCount = static_cast<uint32_t>(kHitCountMask);
    static constexpr uint32_t kMaxDisplacement = static_cast<uint32_t>(kDisplacementMask);

    struct View {
        uint8_t state;
        uint32_t refcount;
        uint32_t hit_count;
        uint32_t displacement;
    };

    static constexpr uint64_t Pack(uint8_t state,
                                  uint32_t refcount,
                                  uint32_t hit_count,
                                  uint32_t displacement) noexcept {
        return (static_cast<uint64_t>(state) & kStateMask) |
               ((static_cast<uint64_t>(refcount) & kRefcountMask) << kRefcountShift) |
               ((static_cast<uint64_t>(hit_count) & kHitCountMask) << kHitCountShift) |
               ((static_cast<uint64_t>(displacement) & kDisplacementMask)
                << kDisplacementShift);
    }

    static constexpr View Decode(uint64_t word) noexcept {
        return View{
            static_cast<uint8_t>((word >> kStateShift) & kStateMask),
            static_cast<uint32_t>((word >> kRefcountShift) & kRefcountMask),
            static_cast<uint32_t>((word >> kHitCountShift) & kHitCountMask),
            static_cast<uint32_t>((word >> kDisplacementShift) & kDisplacementMask)};
    }
};

class ReaderRegistry {
public:
    static constexpr uint64_t kInactiveEpoch = ~uint64_t{0};

    struct ThreadState {
        std::atomic<uint64_t> epoch{kInactiveEpoch};
    };

    std::atomic<uint64_t> global_epoch{1};

    ThreadState& Current() {
        thread_local std::unordered_map<const ReaderRegistry*,
                                       std::shared_ptr<ThreadState>>
            thread_states;

        auto it = thread_states.find(this);
        if (it == thread_states.end()) {
            auto state = std::make_shared<ThreadState>();
            it = thread_states.emplace(this, state).first;
            std::lock_guard<std::mutex> lock(registration_mutex_);
            states_.push_back(std::weak_ptr<ThreadState>(std::move(state)));
        }
        return *it->second;
    }

    bool IsRetirementSafe(uint64_t retired_epoch) {
        std::lock_guard<std::mutex> lock(registration_mutex_);
        for (auto& weak_state : states_) {
            std::shared_ptr<ThreadState> state = weak_state.lock();
            if (!state) {
                continue;
            }
            const uint64_t epoch =
                state->epoch.load(std::memory_order_acquire);
            if (epoch != kInactiveEpoch && epoch <= retired_epoch) {
                return false;
            }
        }
        return true;
    }

private:
    std::mutex registration_mutex_;
    std::vector<std::weak_ptr<ThreadState>> states_;
};

class ReaderGuard {
public:
    explicit ReaderGuard(ReaderRegistry& registry) : state_(registry.Current()) {
        state_.epoch.store(registry.global_epoch.load(std::memory_order_acquire),
                           std::memory_order_release);
    }

    ~ReaderGuard() {
        state_.epoch.store(ReaderRegistry::kInactiveEpoch,
                           std::memory_order_release);
    }

    ReaderGuard(const ReaderGuard&) = delete;
    ReaderGuard& operator=(const ReaderGuard&) = delete;

private:
    ReaderRegistry::ThreadState& state_;
};

enum class InsertStatus : uint8_t {
    kInserted,
    kDuplicate,
    kCapacityExceeded,
    kTableFull,
    kValueTooLarge,
    kInvalidCharge,
    kRetry
};

template <class Key, class Value, class Hash = std::hash<Key>>
struct CacheOptions {
    size_t capacity_bytes = 64ULL * 1024ULL * 1024ULL;
    size_t table_slots = 4096;
    size_t max_load_percent = 80;
    bool strict_capacity_limit = false;
    uint32_t hit_saturation = 8;
    size_t clock_rounds = 6;
    std::function<void(const Key&, const Value&, size_t)> on_evict;
    Hash hasher{};
};

template <class Key, class Value>
struct HyperClockEntry : std::enable_shared_from_this<HyperClockEntry<Key, Value>> {
    Key key;
    Value value;
    size_t charge;

    HyperClockEntry(Key entry_key, Value entry_value, size_t entry_charge)
        : key(std::move(entry_key)),
          value(std::move(entry_value)),
          charge(entry_charge) {}
};

template <class Key, class Value>
struct HyperClockSlot {
    std::atomic<uint64_t> meta{0};
    std::atomic<HyperClockEntry<Key, Value>*> published{nullptr};
    std::shared_ptr<HyperClockEntry<Key, Value>> owner;
};

template <class Key, class Value, class Hash>
class CacheImpl;

template <class Key, class Value, class Hash = std::hash<Key>>
class CacheHandle {
public:
    CacheHandle() noexcept = default;
    ~CacheHandle();

    CacheHandle(CacheHandle&& other) noexcept;
    CacheHandle& operator=(CacheHandle&& other) noexcept;

    CacheHandle(const CacheHandle&) = delete;
    CacheHandle& operator=(const CacheHandle&) = delete;

    bool Valid() const noexcept {
        return !released_ && entry_ != nullptr;
    }

    const Key& key() const {
        return entry_->key;
    }

    Value& value() {
        return entry_->value;
    }

    const Value& value() const {
        return entry_->value;
    }

    size_t charge() const {
        return entry_->charge;
    }

    void Release();

private:
    friend class CacheImpl<Key, Value, Hash>;

    using ImplType = CacheImpl<Key, Value, Hash>;
    using EntryType = HyperClockEntry<Key, Value>;
    using SlotType = HyperClockSlot<Key, Value>;

    CacheHandle(std::shared_ptr<ImplType> impl,
                SlotType* slot,
                std::shared_ptr<EntryType> entry);
    void Reset();

    std::shared_ptr<ImplType> impl_;
    SlotType* slot_ = nullptr;
    std::shared_ptr<EntryType> entry_;
    bool released_ = false;
};

template <class Key, class Value, class Hash = std::hash<Key>>
struct CacheInsertResult {
    InsertStatus status = InsertStatus::kRetry;
    CacheHandle<Key, Value, Hash> handle;
};

struct CacheDebugReport {
    bool ok = false;
    size_t occupied = 0;
    size_t evicted = 0;
    size_t constructing = 0;
    size_t empty = 0;
    std::vector<std::string> errors;
};

template <class EntryType>
struct RetiredEntry {
    uint64_t epoch;
    std::shared_ptr<EntryType> entry;
    bool callback_completed = false;
};

template <class Key, class Value, class Hash = std::hash<Key>>
class CacheImpl : public std::enable_shared_from_this<CacheImpl<Key, Value, Hash>> {
    public:
    using OptionsType = CacheOptions<Key, Value, Hash>;
    using EntryType = HyperClockEntry<Key, Value>;
    using SlotType = HyperClockSlot<Key, Value>;
    using HandleType = CacheHandle<Key, Value, Hash>;
    using InsertResultType = CacheInsertResult<Key, Value, Hash>;

    explicit CacheImpl(OptionsType options)
        : options_(std::move(options)),
          hasher_(options_.hasher),
          slot_count_(RoundUpPowerOfTwo(options_.table_slots)),
          mask_(slot_count_ - 1),
          load_threshold_(ComputeLoadThreshold(slot_count_,
                                                options_.max_load_percent)),
          slots_(slot_count_) {
        if (options_.capacity_bytes == 0) {
            throw std::invalid_argument("HyperClockCache capacity_bytes must be nonzero");
        }
        if (options_.max_load_percent < 1 || options_.max_load_percent > 100) {
            throw std::invalid_argument("max_load_percent must be in [1, 100]");
        }
        if (options_.hit_saturation == 0 ||
            options_.hit_saturation > ClockMeta::kMaxHitCount) {
            throw std::invalid_argument("hit_saturation is outside the packed hit field");
        }
        if (slot_count_ > static_cast<size_t>(ClockMeta::kMaxDisplacement) + 1ULL) {
            throw std::invalid_argument("table_slots is too large for displacement field");
        }
        clock_hand_.store(slot_count_ - 1, std::memory_order_release);
    }

    std::optional<HandleType> Lookup(const Key& key) {
        ReaderGuard reader_guard(readers_);
        lookup_calls_.fetch_add(1, std::memory_order_relaxed);

        const size_t home = HashKey(key);
        size_t index = home;
        for (size_t probe = 0; probe < slot_count_; ++probe) {
            SlotType& slot = slots_[index];
            const uint64_t word = slot.meta.load(std::memory_order_acquire);
            const ClockMeta::View view = ClockMeta::Decode(word);

            if (view.state == ClockMeta::kEmpty) {
                break;
            }
            if (view.state == ClockMeta::kUnderConstruction ||
                view.state == ClockMeta::kEvicted) {
                index = (index + 1) & mask_;
                continue;
            }

            EntryType* entry = slot.published.load(std::memory_order_acquire);
            if (entry == nullptr) {
                index = (index + 1) & mask_;
                continue;
            }

            if (entry->key == key) {
                HandleType handle = PinAndMakeHandle(slot, entry, word);
                if (handle.Valid()) {
                    successful_lookups_.fetch_add(1, std::memory_order_relaxed);
                    return std::optional<HandleType>(std::move(handle));
                }
            }

            index = (index + 1) & mask_;
        }

        return std::nullopt;
    }

    InsertResultType Insert(const Key& key, Value value, size_t charge) {
        if (charge == 0) {
            return InsertResultType{InsertStatus::kInvalidCharge, HandleType{}};
        }
        if (charge > options_.capacity_bytes) {
            return InsertResultType{InsertStatus::kValueTooLarge, HandleType{}};
        }

        std::vector<RetiredEntry<EntryType>> reclaimed;
        InsertResultType result;
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            result = InsertLocked(key, std::move(value), charge);
            ReclaimRetiredLocked(reclaimed);
        }

        for (const RetiredEntry<EntryType>& retired : reclaimed) {
            if (!retired.callback_completed) {
                InvokeEvictionCallback(*retired.entry);
            }
        }
        return result;
    }

    bool Erase(const Key& key) {
        std::vector<RetiredEntry<EntryType>> reclaimed;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            found = EraseLocked(key);
            ReclaimRetiredLocked(reclaimed);
        }
        for (const RetiredEntry<EntryType>& retired : reclaimed) {
            if (!retired.callback_completed) {
                InvokeEvictionCallback(*retired.entry);
            }
        }
        return found;
    }

    void Drain() {
        std::vector<RetiredEntry<EntryType>> reclaimed;
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            ReclaimRetiredLocked(reclaimed);
        }
        for (const RetiredEntry<EntryType>& retired : reclaimed) {
            if (!retired.callback_completed) {
                InvokeEvictionCallback(*retired.entry);
            }
        }
    }

    bool ReleasePin(SlotType* slot) noexcept {
        uint64_t word = slot->meta.load(std::memory_order_acquire);
        for (;;) {
            const ClockMeta::View view = ClockMeta::Decode(word);
            if (view.refcount == 0) {
                return false;
            }

            const uint64_t next = ClockMeta::Pack(
                view.state, view.refcount - 1, view.hit_count, view.displacement);
            if (slot->meta.compare_exchange_weak(
                    word, next, std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return view.state == ClockMeta::kEvicted && view.refcount == 1;
            }
        }
    }

    void FinishZombieRelease(const EntryType& entry) {
        used_charge_.fetch_sub(entry.charge, std::memory_order_acq_rel);
        InvokeEvictionCallback(entry);
    }

    void CompleteZombieRelease(SlotType* slot,
                               std::shared_ptr<EntryType> handle_entry) {
        FinishZombieRelease(*handle_entry);

        std::vector<RetiredEntry<EntryType>> reclaimed;
        {
            std::lock_guard<std::mutex> lock(mutation_mutex_);
            const uint64_t word =
                slot == nullptr ? 0 : slot->meta.load(std::memory_order_acquire);
            const ClockMeta::View view = ClockMeta::Decode(word);
            EntryType* published =
                slot == nullptr ? nullptr
                                : slot->published.load(std::memory_order_acquire);

            const bool still_owned_by_slot =
                slot != nullptr && view.state == ClockMeta::kEvicted &&
                view.refcount == 0 && published == handle_entry.get() &&
                slot->owner.get() == handle_entry.get();

            if (still_owned_by_slot) {
                slot->published.store(nullptr, std::memory_order_release);
                std::shared_ptr<EntryType> slot_owner =
                    std::move(slot->owner);
                retired_.push_back(RetiredEntry<EntryType>{
                    readers_.global_epoch.load(std::memory_order_acquire),
                    std::move(slot_owner), true});
            } else {
                retired_.push_back(RetiredEntry<EntryType>{
                    readers_.global_epoch.load(std::memory_order_acquire),
                    std::move(handle_entry), true});
            }
            ReclaimRetiredLocked(reclaimed);
        }

        for (const RetiredEntry<EntryType>& retired : reclaimed) {
            if (!retired.callback_completed) {
                InvokeEvictionCallback(*retired.entry);
            }
        }
    }

    CacheDebugReport DebugVerify() {
        std::lock_guard<std::mutex> lock(mutation_mutex_);
        CacheDebugReport report;

        for (size_t index = 0; index < slot_count_; ++index) {
            SlotType& slot = slots_[index];
            const ClockMeta::View view =
                ClockMeta::Decode(slot.meta.load(std::memory_order_acquire));

            if (view.state == ClockMeta::kEmpty) {
                ++report.empty;
                continue;
            }
            if (view.state == ClockMeta::kEvicted) {
                ++report.evicted;
                continue;
            }
            if (view.state == ClockMeta::kUnderConstruction) {
                ++report.constructing;
                continue;
            }

            ++report.occupied;
            EntryType* entry = slot.published.load(std::memory_order_acquire);
            if (entry == nullptr) {
                report.errors.push_back("occupied slot has no published entry");
                continue;
            }

            const size_t home = HashKey(entry->key);
            const size_t displacement = (index - home) & mask_;
            if (displacement != static_cast<size_t>(view.displacement)) {
                report.errors.push_back(
                    "displacement metadata does not match slot position");
            }

            bool reachable = false;
            for (size_t probe = 0; probe < slot_count_; ++probe) {
                const size_t candidate_index = (home + probe) & mask_;
                SlotType& candidate_slot = slots_[candidate_index];
                const ClockMeta::View candidate_view = ClockMeta::Decode(
                    candidate_slot.meta.load(std::memory_order_acquire));

                if (candidate_view.state == ClockMeta::kEmpty) {
                    break;
                }
                if (candidate_view.state != ClockMeta::kOccupied) {
                    continue;
                }

                EntryType* candidate =
                    candidate_slot.published.load(std::memory_order_acquire);
                if (candidate != nullptr && candidate->key == entry->key) {
                    if (candidate_index == index) {
                        reachable = true;
                    } else {
                        report.errors.push_back("duplicate reachable key in table");
                    }
                }
            }

            if (!reachable) {
                report.errors.push_back("occupied key is not reachable by probing");
            }
        }

        report.ok = report.errors.empty();
        return report;
    }

    std::vector<Key> DebugKeys() {
        std::lock_guard<std::mutex> lock(mutation_mutex_);
        std::vector<Key> keys;
        keys.reserve(live_entries_.load(std::memory_order_acquire));
        for (SlotType& slot : slots_) {
            const ClockMeta::View view =
                ClockMeta::Decode(slot.meta.load(std::memory_order_acquire));
            if (view.state == ClockMeta::kOccupied) {
                EntryType* entry = slot.published.load(std::memory_order_acquire);
                if (entry != nullptr) {
                    keys.push_back(entry->key);
                }
            }
        }
        return keys;
    }

    size_t slot_count() const noexcept { return slot_count_; }
    size_t live_entries() const noexcept {
        return live_entries_.load(std::memory_order_acquire);
    }
    size_t charged_bytes() const noexcept {
        return used_charge_.load(std::memory_order_acquire);
    }
    size_t outstanding_handles() const noexcept {
        return outstanding_handles_.load(std::memory_order_acquire);
    }
    void AddOutstandingHandle() noexcept {
        outstanding_handles_.fetch_add(1, std::memory_order_relaxed);
    }
    void RemoveOutstandingHandle() noexcept {
        outstanding_handles_.fetch_sub(1, std::memory_order_relaxed);
    }
    uint64_t lookup_calls() const noexcept {
        return lookup_calls_.load(std::memory_order_relaxed);
    }
    uint64_t successful_lookups() const noexcept {
        return successful_lookups_.load(std::memory_order_relaxed);
    }
    uint64_t eviction_count() const noexcept {
        return eviction_count_.load(std::memory_order_acquire);
    }

private:
    enum class ClockAction { kNoCandidate, kPinned, kSecondChance, kEvicted, kContention };

    static size_t RoundUpPowerOfTwo(size_t value) {
        if (value < 16) {
            value = 16;
        }
        --value;
        for (int shift = 1; shift < 64; shift <<= 1) {
            value |= value >> shift;
        }
        return value + 1;
    }

    static size_t ComputeLoadThreshold(size_t slots, size_t percent) {
        const size_t threshold = (slots * percent) / 100ULL;
        return threshold == 0 ? 1 : threshold;
    }

    size_t HashKey(const Key& key) const {
        return static_cast<size_t>(hasher_(key)) & mask_;
    }

    void InvokeEvictionCallback(const EntryType& entry) {
        if (options_.on_evict) {
            options_.on_evict(entry.key, entry.value, entry.charge);
        }
    }

    HandleType PinAndMakeHandle(SlotType& slot,
                                EntryType* entry,
                                uint64_t current_word) {
        uint64_t word = current_word;
        const uint32_t saturation =
            std::min<uint32_t>(options_.hit_saturation, ClockMeta::kMaxHitCount);

        for (unsigned attempts = 0; attempts < 256; ++attempts) {
            const ClockMeta::View view = ClockMeta::Decode(word);
            if (view.state != ClockMeta::kOccupied) {
                return HandleType{};
            }
            if (view.refcount >= ClockMeta::kMaxRefcount) {
                return HandleType{};
            }

            const uint32_t hit_count =
                view.hit_count >= saturation ? saturation : view.hit_count + 1U;
            const uint64_t next_word = ClockMeta::Pack(
                ClockMeta::kOccupied, view.refcount + 1U, hit_count,
                view.displacement);

            if (slot.meta.compare_exchange_weak(
                    word, next_word, std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return HandleType(this->shared_from_this(), &slot,
                                  entry->shared_from_this());
            }
        }
        return HandleType{};
    }

    bool PressureSatisfied(size_t incoming_charge) const {
        const size_t used = used_charge_.load(std::memory_order_acquire);
        bool charge_ok;
        if (used >= options_.capacity_bytes) {
            charge_ok = false;
        } else {
            charge_ok = used + incoming_charge <= options_.capacity_bytes;
        }
        const bool slot_ok =
            live_entries_.load(std::memory_order_acquire) < load_threshold_;
        return charge_ok && slot_ok;
    }

    void EvictForPressureLocked(size_t incoming_charge) {
        if (PressureSatisfied(incoming_charge)) {
            return;
        }

        const size_t rounds = std::max<size_t>(1, options_.clock_rounds);
        for (size_t round = 0; round < rounds; ++round) {
            bool made_progress = false;
            for (size_t visited = 0; visited < slot_count_; ++visited) {
                const size_t index =
                    clock_hand_.fetch_sub(1, std::memory_order_acq_rel) & mask_;
                const ClockAction action = ClockSlotLocked(slots_[index]);
                if (action != ClockAction::kNoCandidate) {
                    made_progress = true;
                }
                if (PressureSatisfied(incoming_charge)) {
                    return;
                }
            }
            if (!made_progress) {
                return;
            }
        }
    }

    ClockAction ClockSlotLocked(SlotType& slot) {
        uint64_t word = slot.meta.load(std::memory_order_acquire);
        for (int attempt = 0; attempt < 32; ++attempt) {
            const ClockMeta::View view = ClockMeta::Decode(word);
            if (view.state != ClockMeta::kOccupied) {
                return ClockAction::kNoCandidate;
            }
            if (view.refcount != 0) {
                return ClockAction::kPinned;
            }

            if (view.hit_count > 0) {
                const uint64_t next_word = ClockMeta::Pack(
                    ClockMeta::kOccupied, 0, view.hit_count - 1U,
                    view.displacement);
                if (slot.meta.compare_exchange_weak(
                        word, next_word, std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    return ClockAction::kSecondChance;
                }
                continue;
            }

            const uint64_t evicted_word = ClockMeta::Pack(
                ClockMeta::kEvicted, 0, 0, view.displacement);
            if (slot.meta.compare_exchange_weak(
                    word, evicted_word, std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                EvictOccupiedSlotLocked(slot);
                return ClockAction::kEvicted;
            }
        }
        return ClockAction::kContention;
    }

    void EvictOccupiedSlotLocked(SlotType& slot) {
        slot.published.exchange(nullptr, std::memory_order_acq_rel);
        std::shared_ptr<EntryType> owner = std::move(slot.owner);
        if (!owner) {
            return;
        }

        used_charge_.fetch_sub(owner->charge, std::memory_order_acq_rel);
        live_entries_.fetch_sub(1, std::memory_order_acq_rel);
        eviction_count_.fetch_add(1, std::memory_order_acq_rel);
        retired_.push_back(RetiredEntry<EntryType>{
            readers_.global_epoch.load(std::memory_order_acquire),
            std::move(owner)});
    }

    void ReclaimRetiredLocked(
        std::vector<RetiredEntry<EntryType>>& reclaimed) {
        readers_.global_epoch.fetch_add(1, std::memory_order_acq_rel);
        for (auto it = retired_.begin(); it != retired_.end();) {
            if (readers_.IsRetirementSafe(it->epoch)) {
                reclaimed.push_back(std::move(*it));
                it = retired_.erase(it);
            } else {
                ++it;
            }
        }
    }

    InsertResultType InsertLocked(const Key& key,
                                   Value value,
                                   size_t charge) {
        EvictForPressureLocked(charge);

        const size_t home = HashKey(key);
        size_t index = home;
        size_t first_tomb_index = static_cast<size_t>(-1);
        size_t first_tomb_distance = 0;
        size_t chosen_index = static_cast<size_t>(-1);
        size_t chosen_distance = 0;
        SlotType* duplicate_slot = nullptr;
        EntryType* duplicate_entry = nullptr;
        uint64_t duplicate_word = 0;

        for (size_t probe = 0; probe < slot_count_; ++probe) {
            SlotType& slot = slots_[index];
            const ClockMeta::View view =
                ClockMeta::Decode(slot.meta.load(std::memory_order_acquire));

            if (view.state == ClockMeta::kEmpty) {
                if (first_tomb_index != static_cast<size_t>(-1)) {
                    chosen_index = first_tomb_index;
                    chosen_distance = first_tomb_distance;
                } else {
                    chosen_index = index;
                    chosen_distance = probe;
                }
                break;
            }

            if (view.state == ClockMeta::kEvicted) {
                if (view.refcount == 0 &&
                    first_tomb_index == static_cast<size_t>(-1)) {
                    first_tomb_index = index;
                    first_tomb_distance = probe;
                }
                index = (index + 1) & mask_;
                continue;
            }

            if (view.state == ClockMeta::kUnderConstruction) {
                index = (index + 1) & mask_;
                continue;
            }

            EntryType* entry = slot.published.load(std::memory_order_acquire);
            if (entry != nullptr && entry->key == key) {
                duplicate_slot = &slot;
                duplicate_entry = entry;
                duplicate_word = slot.meta.load(std::memory_order_acquire);
                break;
            }

            index = (index + 1) & mask_;
        }

        if (duplicate_slot == nullptr &&
            chosen_index == static_cast<size_t>(-1) &&
            first_tomb_index != static_cast<size_t>(-1)) {
            chosen_index = first_tomb_index;
            chosen_distance = first_tomb_distance;
        }

        if (duplicate_slot != nullptr) {
            HandleType handle =
                PinAndMakeHandle(*duplicate_slot, duplicate_entry, duplicate_word);
            if (!handle.Valid()) {
                return InsertResultType{InsertStatus::kRetry, HandleType{}};
            }
            return InsertResultType{InsertStatus::kDuplicate, std::move(handle)};
        }

        if (options_.strict_capacity_limit &&
            used_charge_.load(std::memory_order_acquire) + charge >
                options_.capacity_bytes) {
            return InsertResultType{InsertStatus::kCapacityExceeded, HandleType{}};
        }

        if (chosen_index == static_cast<size_t>(-1)) {
            return InsertResultType{InsertStatus::kTableFull, HandleType{}};
        }

        auto entry = std::make_shared<EntryType>(key, std::move(value), charge);
        SlotType& slot = slots_[chosen_index];
        slot.owner = entry;
        slot.published.store(entry.get(), std::memory_order_release);

        const uint32_t initial_hits =
            std::min<uint32_t>(options_.hit_saturation, 1U);
        const uint64_t meta = ClockMeta::Pack(
            ClockMeta::kOccupied, 1U, initial_hits,
            static_cast<uint32_t>(chosen_distance));
        slot.meta.store(meta, std::memory_order_release);

        used_charge_.fetch_add(charge, std::memory_order_acq_rel);
        live_entries_.fetch_add(1, std::memory_order_acq_rel);

        return InsertResultType{
            InsertStatus::kInserted,
            HandleType(this->shared_from_this(), &slot, std::move(entry))};
    }

    bool EraseLocked(const Key& key) {
        const size_t home = HashKey(key);
        size_t index = home;

        for (size_t probe = 0; probe < slot_count_; ++probe) {
            SlotType& slot = slots_[index];
            const uint64_t word = slot.meta.load(std::memory_order_acquire);
            const ClockMeta::View view = ClockMeta::Decode(word);

            if (view.state == ClockMeta::kEmpty) {
                break;
            }
            if (view.state == ClockMeta::kUnderConstruction ||
                view.state == ClockMeta::kEvicted) {
                index = (index + 1) & mask_;
                continue;
            }

            EntryType* entry = slot.published.load(std::memory_order_acquire);
            if (entry != nullptr && entry->key == key) {
                return MarkSlotErasedLocked(slot, word);
            }
            index = (index + 1) & mask_;
        }
        return false;
    }

    bool MarkSlotErasedLocked(SlotType& slot, uint64_t current_word) {
        uint64_t word = current_word;
        for (int attempt = 0; attempt < 32; ++attempt) {
            const ClockMeta::View view = ClockMeta::Decode(word);
            if (view.state != ClockMeta::kOccupied) {
                return false;
            }

            if (view.refcount == 0) {
                const uint64_t erased_word = ClockMeta::Pack(
                    ClockMeta::kEvicted, 0, 0, view.displacement);
                if (slot.meta.compare_exchange_weak(
                        word, erased_word, std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    EvictOccupiedSlotLocked(slot);
                    return true;
                }
            } else {
                const uint64_t zombie_word = ClockMeta::Pack(
                    ClockMeta::kEvicted, view.refcount, view.hit_count,
                    view.displacement);
                if (slot.meta.compare_exchange_weak(
                        word, zombie_word, std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    live_entries_.fetch_sub(1, std::memory_order_acq_rel);
                    eviction_count_.fetch_add(1, std::memory_order_acq_rel);
                    return true;
                }
            }
        }
        return false;
    }

    OptionsType options_;
    Hash hasher_;
    const size_t slot_count_;
    const size_t mask_;
    const size_t load_threshold_;
    std::vector<SlotType> slots_;
    std::mutex mutation_mutex_;
    ReaderRegistry readers_;
    std::atomic<size_t> clock_hand_{0};
    std::atomic<size_t> used_charge_{0};
    std::atomic<size_t> live_entries_{0};
    std::atomic<uint64_t> lookup_calls_{0};
    std::atomic<uint64_t> successful_lookups_{0};
    std::atomic<uint64_t> eviction_count_{0};
    std::atomic<size_t> outstanding_handles_{0};
    std::vector<RetiredEntry<EntryType>> retired_;
};

template <class Key, class Value, class Hash>
CacheHandle<Key, Value, Hash>::CacheHandle(
    std::shared_ptr<ImplType> impl,
    SlotType* slot,
    std::shared_ptr<EntryType> entry)
    : impl_(std::move(impl)),
      slot_(slot),
      entry_(std::move(entry)),
      released_(false) {
    impl_->AddOutstandingHandle();
}

template <class Key, class Value, class Hash>
CacheHandle<Key, Value, Hash>::~CacheHandle() {
    Reset();
}

template <class Key, class Value, class Hash>
CacheHandle<Key, Value, Hash>::CacheHandle(CacheHandle&& other) noexcept
    : impl_(std::move(other.impl_)),
      slot_(other.slot_),
      entry_(std::move(other.entry_)),
      released_(other.released_) {
    other.slot_ = nullptr;
    other.released_ = true;
}

template <class Key, class Value, class Hash>
CacheHandle<Key, Value, Hash>& CacheHandle<Key, Value, Hash>::operator=(
    CacheHandle&& other) noexcept {
    if (this != &other) {
        Reset();
        impl_ = std::move(other.impl_);
        slot_ = other.slot_;
        entry_ = std::move(other.entry_);
        released_ = other.released_;
        other.slot_ = nullptr;
        other.released_ = true;
    }
    return *this;
}

template <class Key, class Value, class Hash>
void CacheHandle<Key, Value, Hash>::Release() {
    Reset();
}

template <class Key, class Value, class Hash>
void CacheHandle<Key, Value, Hash>::Reset() {
    if (released_ || entry_ == nullptr) {
        return;
    }
    released_ = true;

    bool zombie_final_release = false;
    if (impl_ != nullptr && slot_ != nullptr) {
        zombie_final_release = impl_->ReleasePin(slot_);
    }
    SlotType* slot = slot_;

    std::shared_ptr<EntryType> entry = std::move(entry_);
    std::shared_ptr<ImplType> impl = std::move(impl_);
    slot_ = nullptr;

    if (zombie_final_release && impl != nullptr && entry != nullptr) {
        impl->CompleteZombieRelease(slot, std::move(entry));
    }
    if (impl != nullptr) {
        impl->RemoveOutstandingHandle();
    }
}

template <class Key, class Value, class Hash = std::hash<Key>>
class HyperClockCache {
public:
    using Options = CacheOptions<Key, Value, Hash>;
    using Handle = CacheHandle<Key, Value, Hash>;
    using InsertResult = CacheInsertResult<Key, Value, Hash>;
    using DebugReport = CacheDebugReport;

    explicit HyperClockCache(Options options = Options{})
        : impl_(std::make_shared<CacheImpl<Key, Value, Hash>>(std::move(options))) {}

    HyperClockCache(const HyperClockCache&) = delete;
    HyperClockCache& operator=(const HyperClockCache&) = delete;
    HyperClockCache(HyperClockCache&&) noexcept = default;
    HyperClockCache& operator=(HyperClockCache&&) noexcept = default;

    std::optional<Handle> Lookup(const Key& key) {
        return impl_->Lookup(key);
    }

    void Release(Handle& handle) {
        handle.Release();
    }

    InsertResult Insert(const Key& key, Value value, size_t charge = 1) {
        return impl_->Insert(key, std::move(value), charge);
    }

    bool Erase(const Key& key) {
        return impl_->Erase(key);
    }

    void Drain() {
        impl_->Drain();
    }

    DebugReport DebugVerify() {
        return impl_->DebugVerify();
    }

    std::vector<Key> DebugKeys() {
        return impl_->DebugKeys();
    }

    size_t slot_count() const noexcept { return impl_->slot_count(); }
    size_t live_entries() const noexcept { return impl_->live_entries(); }
    size_t charged_bytes() const noexcept { return impl_->charged_bytes(); }
    size_t outstanding_handles() const noexcept {
        return impl_->outstanding_handles();
    }
    uint64_t lookup_calls() const noexcept { return impl_->lookup_calls(); }
    uint64_t successful_lookups() const noexcept {
        return impl_->successful_lookups();
    }
    uint64_t eviction_count() const noexcept { return impl_->eviction_count(); }

private:
    std::shared_ptr<CacheImpl<Key, Value, Hash>> impl_;
};

} // namespace hcc

#endif
