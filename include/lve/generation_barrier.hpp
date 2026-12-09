#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace lve {

// Generation grace-period read barrier.
//
// A reading thread owns a Reader slot. Every read-side critical section announces
// the current generation before it loads a tree pointer. A reclaimer that has
// already published a CAS replacement advances the generation and waits until
// every reader in the old generation has left its critical section. Objects
// detached by CAS may therefore be destroyed only after wait_grace() returns.
class GenerationBarrier {
public:
  class Reader;
  class ReadScope;

  GenerationBarrier() = default;
  GenerationBarrier(const GenerationBarrier&) = delete;
  GenerationBarrier& operator=(const GenerationBarrier&) = delete;

  std::uint64_t current_generation() const {
    return current_generation_.load(std::memory_order_acquire);
  }

  std::uint64_t completed_generation() const {
    return completed_generation_.load(std::memory_order_acquire);
  }

  std::size_t reader_slot_count() const {
    std::lock_guard<std::mutex> lock(slots_mutex_);
    return slots_.size();
  }

  // Advances the reclamation generation and waits for all scopes that announced
  // the previous generation or earlier. Returns the generation being reclaimed.
  std::uint64_t wait_grace() {
    const std::uint64_t old_generation =
        current_generation_.fetch_add(1, std::memory_order_acq_rel);
    wait_for_generation(old_generation);
    completed_generation_.store(old_generation, std::memory_order_release);
    return old_generation;
  }

  // Strong quiescence wait used by tests and shutdown paths.
  void wait_for_all_readers() {
    wait_for_generation(current_generation_.load(std::memory_order_acquire));
  }

private:
  struct Slot {
    alignas(64) std::atomic<std::uint64_t> generation{0};
    alignas(64) std::atomic<std::uint32_t> active{0};
  };

  friend class Reader;
  friend class ReadScope;

  Slot* add_slot() {
    std::lock_guard<std::mutex> lock(slots_mutex_);
    auto slot = std::make_unique<Slot>();
    Slot* raw = slot.get();
    slots_.push_back(std::move(slot));
    return raw;
  }

  void remove_slot(Slot* target) {
    std::lock_guard<std::mutex> lock(slots_mutex_);
    for (auto it = slots_.begin(); it != slots_.end(); ++it) {
      if (it->get() == target) {
        slots_.erase(it);
        break;
      }
    }
  }

  void enter(Slot* slot) {
    const std::uint64_t generation = current_generation_.load(std::memory_order_acquire);
    slot->generation.store(generation, std::memory_order_relaxed);
    slot->active.store(1, std::memory_order_release);
  }

  void leave(Slot* slot) {
    slot->active.store(0, std::memory_order_release);
  }

  std::uint64_t slot_generation(const Slot* slot) const {
    return slot->generation.load(std::memory_order_acquire);
  }

  bool slot_active(const Slot* slot) const {
    return slot->active.load(std::memory_order_acquire) != 0;
  }

  bool has_reader_at_or_before(std::uint64_t generation) const {
    std::lock_guard<std::mutex> lock(slots_mutex_);
    for (const auto& slot : slots_) {
      if (slot->active.load(std::memory_order_acquire) != 0 &&
          slot->generation.load(std::memory_order_acquire) <= generation) {
        return true;
      }
    }
    return false;
  }

  void wait_for_generation(std::uint64_t generation) const {
    while (has_reader_at_or_before(generation)) {
      std::this_thread::yield();
      std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
  }

  mutable std::mutex slots_mutex_;
  std::vector<std::unique_ptr<Slot>> slots_;
  std::atomic<std::uint64_t> current_generation_{1};
  std::atomic<std::uint64_t> completed_generation_{0};
};

class GenerationBarrier::ReadScope {
public:
  explicit ReadScope(Reader& reader);
  ~ReadScope();

  ReadScope(const ReadScope&) = delete;
  ReadScope& operator=(const ReadScope&) = delete;

  ReadScope(ReadScope&& other) noexcept;
  ReadScope& operator=(ReadScope&&) = delete;

  std::uint64_t generation() const;

private:
  Reader* reader_;
  bool active_;
};

class GenerationBarrier::Reader {
public:
  explicit Reader(GenerationBarrier& barrier) : barrier_(&barrier), slot_(barrier.add_slot()) {}

  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;

  Reader(Reader&& other) noexcept
      : barrier_(other.barrier_), slot_(other.slot_) {
    other.slot_ = nullptr;
  }

  ~Reader() {
    if (slot_ != nullptr) {
      barrier_->remove_slot(slot_);
    }
  }

  ReadScope enter();

  bool active() const { return barrier_->slot_active(slot_); }
  std::uint64_t generation() const { return barrier_->slot_generation(slot_); }

private:
  friend class ReadScope;

  GenerationBarrier* barrier_;
  GenerationBarrier::Slot* slot_;
};

inline GenerationBarrier::ReadScope::ReadScope(Reader& reader)
    : reader_(&reader), active_(true) {
  reader_->barrier_->enter(reader_->slot_);
}

inline GenerationBarrier::ReadScope::~ReadScope() {
  if (active_) {
    reader_->barrier_->leave(reader_->slot_);
  }
}

inline GenerationBarrier::ReadScope::ReadScope(ReadScope&& other) noexcept
    : reader_(other.reader_), active_(other.active_) {
  other.active_ = false;
}

inline std::uint64_t GenerationBarrier::ReadScope::generation() const {
  return reader_->barrier_->slot_generation(reader_->slot_);
}

inline GenerationBarrier::ReadScope GenerationBarrier::Reader::enter() {
  return ReadScope(*this);
}

}  // namespace lve
