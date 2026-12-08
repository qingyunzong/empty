#pragma once

#include "ttlstore/types.hpp"

#include <atomic>
#include <chrono>
#include <memory>

namespace ttlstore {

class Clock {
 public:
  virtual ~Clock() = default;
  [[nodiscard]] virtual Timestamp now() const noexcept = 0;
};

class SystemClock final : public Clock {
 public:
  [[nodiscard]] Timestamp now() const noexcept override {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }

  [[nodiscard]] static std::shared_ptr<SystemClock> instance() {
    static auto clock = std::make_shared<SystemClock>();
    return clock;
  }
};

class ManualClock final : public Clock {
 public:
  explicit ManualClock(Timestamp initial = 0) : now_(initial) {}

  [[nodiscard]] Timestamp now() const noexcept override {
    return now_.load(std::memory_order_acquire);
  }

  void set(Timestamp value) noexcept { now_.store(value, std::memory_order_release); }

  void advance(std::chrono::nanoseconds delta) noexcept {
    now_.fetch_add(delta.count(), std::memory_order_acq_rel);
  }

 private:
  std::atomic<Timestamp> now_;
};

}  // namespace ttlstore
