#pragma once

#include <cstdint>
#include <limits>

namespace eigrp {

using TimePoint = std::uint64_t;

// A deterministic, monotonic virtual clock.  Routing timers must never be
// driven by wall-clock time in an embeddable control plane: a simulation must
// be able to advance time without sleeping.
class VirtualClock {
public:
    explicit VirtualClock(TimePoint start = 0) : now_(start) {}

    TimePoint now() const noexcept { return now_; }

    void advance(TimePoint delta) {
        const TimePoint limit = std::numeric_limits<TimePoint>::max();
        if (delta > limit - now_) {
            now_ = limit;
        } else {
            now_ += delta;
        }
    }

    void advance_to(TimePoint absolute) {
        if (absolute > now_) {
            now_ = absolute;
        }
    }

private:
    TimePoint now_;
};

} // namespace eigrp
