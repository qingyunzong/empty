// SPDX-License-Identifier: MIT
//
// Injectable clock so Map-Cache TTL logic is deterministic in tests and can
// be driven by an external event loop in embeddings.
#pragma once

#include <chrono>
#include <memory>

namespace lisp {

using TimePoint = std::chrono::steady_clock::time_point;
using Duration = std::chrono::milliseconds;

class Clock {
public:
    virtual ~Clock() = default;
    virtual TimePoint now() const = 0;
};

class SystemClock final : public Clock {
public:
    TimePoint now() const override { return std::chrono::steady_clock::now(); }
};

// Deterministic clock starting at the steady_clock epoch; tests advance it.
class ManualClock final : public Clock {
public:
    ManualClock() = default;
    explicit ManualClock(TimePoint start) : now_(start) {}

    TimePoint now() const override { return now_; }

    void advance(Duration delta) { now_ += delta; }
    void advance(std::chrono::seconds delta) { now_ += delta; }
    void set(TimePoint point) { now_ = point; }

private:
    TimePoint now_{};
};

inline std::shared_ptr<Clock> default_clock() {
    return std::make_shared<SystemClock>();
}

}  // namespace lisp
