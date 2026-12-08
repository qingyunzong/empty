#ifndef SIXLOWPAN_CLOCK_HPP
#define SIXLOWPAN_CLOCK_HPP

#include <chrono>
#include <cstdint>
#include <memory>

namespace sixlowpan {

// Logical millisecond clock used for reassembly timeouts. Production code can
// use SteadyClock; tests inject a ManualClock for deterministic time travel.
class IClock {
public:
    virtual ~IClock() = default;
    virtual uint64_t nowMs() const = 0;
};

class SteadyClock : public IClock {
public:
    uint64_t nowMs() const override {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }
};

class ManualClock : public IClock {
public:
    explicit ManualClock(uint64_t initialMs = 0) : currentMs_(initialMs) {}
    uint64_t nowMs() const override { return currentMs_; }
    void advance(uint64_t deltaMs) { currentMs_ += deltaMs; }
    void set(uint64_t valueMs) { currentMs_ = valueMs; }

private:
    uint64_t currentMs_;
};

}  // namespace sixlowpan

#endif
