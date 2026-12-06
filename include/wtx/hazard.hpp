#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

namespace wtx {

// Thread-safe hazard pointer registry.
//
// Readers/writers publish the address of a page (or index array) they are
// about to dereference into a registry slot, then re-validate the source
// pointer. The eviction side only retires objects; actual reclamation happens
// once no slot references the object anymore. Each thread may hold several
// guards (slots) simultaneously, e.g. one for the parent index array and one
// for the leaf page while descending the tree.
class HazardRegistry {
public:
  static constexpr std::size_t kMaxSlots = 512;

  class Guard {
  public:
    Guard() = default;
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
    Guard(Guard&& other) noexcept : reg_(other.reg_), slot_(other.slot_) {
      other.reg_ = nullptr;
    }
    Guard& operator=(Guard&& other) noexcept {
      if (this != &other) {
        reset();
        reg_ = other.reg_;
        slot_ = other.slot_;
        other.reg_ = nullptr;
      }
      return *this;
    }
    ~Guard() { reset(); }

    bool valid() const { return reg_ != nullptr; }
    explicit operator bool() const { return valid(); }
    std::size_t slot_index() const { return slot_; }

    void reset() {
      if (reg_ != nullptr) {
        reg_->release(slot_);
        reg_ = nullptr;
      }
    }

    // Publishes the protected pointer. Sequentially consistent so that a
    // subsequent validation load cannot be reordered before this store.
    void protect(const void* p) {
      if (reg_ != nullptr) {
        reg_->slots_[slot_].ptr.store(p, std::memory_order_seq_cst);
      }
    }

    const void* get() const {
      return reg_ != nullptr ? reg_->slots_[slot_].ptr.load(std::memory_order_acquire)
                             : nullptr;
    }

  private:
    friend class HazardRegistry;
    Guard(HazardRegistry* reg, std::size_t slot) : reg_(reg), slot_(slot) {}

    HazardRegistry* reg_ = nullptr;
    std::size_t slot_ = 0;
  };

  // Acquires a slot, spinning (with yields) until one is free. Never fails,
  // so callers can rely on the guard being usable.
  Guard acquire() {
    for (;;) {
      Guard g = try_acquire();
      if (g.valid()) {
        return g;
      }
      std::this_thread::yield();
    }
  }

  // Non-blocking variant; returns an invalid guard when all slots are taken.
  Guard try_acquire() {
    const std::uint64_t tok = token();
    for (std::size_t i = 0; i < kMaxSlots; ++i) {
      std::uint64_t expected = 0;
      if (slots_[i].owner.compare_exchange_strong(expected, tok,
                                                  std::memory_order_acq_rel)) {
        return Guard(this, i);
      }
    }
    return Guard();
  }

  // True while any thread currently holds a hazard pointer to `p`.
  bool is_hazardous(const void* p) const {
    return is_hazardous_except(p, kMaxSlots);
  }

  // Like is_hazardous, but ignores one slot (used by an evictor that holds
  // its own hazard pointer on the object it is about to unlink).
  bool is_hazardous_except(const void* p, std::size_t except_slot) const {
    for (std::size_t i = 0; i < kMaxSlots; ++i) {
      if (i == except_slot) {
        continue;
      }
      if (slots_[i].owner.load(std::memory_order_acquire) != 0 &&
          slots_[i].ptr.load(std::memory_order_acquire) == p) {
        return true;
      }
    }
    return false;
  }

  std::size_t active_slots() const {
    std::size_t n = 0;
    for (std::size_t i = 0; i < kMaxSlots; ++i) {
      if (slots_[i].owner.load(std::memory_order_acquire) != 0) {
        ++n;
      }
    }
    return n;
  }

private:
  struct alignas(64) Slot {
    std::atomic<const void*> ptr{nullptr};
    std::atomic<std::uint64_t> owner{0};
  };

  void release(std::size_t slot) {
    slots_[slot].ptr.store(nullptr, std::memory_order_release);
    slots_[slot].owner.store(0, std::memory_order_release);
  }

  static std::uint64_t token() {
    thread_local std::uint64_t tok =
        next_token().fetch_add(1, std::memory_order_relaxed) + 1;
    return tok;
  }

  static std::atomic<std::uint64_t>& next_token() {
    static std::atomic<std::uint64_t> tok{0};
    return tok;
  }

  Slot slots_[kMaxSlots];
};

} // namespace wtx
