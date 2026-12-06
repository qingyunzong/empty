#pragma once

#include <cstdint>

namespace smq {

class DeterministicRng {
public:
    explicit DeterministicRng(uint64_t seed = 0x9e3779b97f4a7c15ULL) : state_(seed != 0 ? seed : 0x9e3779b97f4a7c15ULL) {}

    uint64_t next_u64() {
        uint64_t z = (state_ += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    uint64_t below(uint64_t bound) {
        if (bound == 0) {
            return 0;
        }
        return next_u64() % bound;
    }

    int64_t symmetric_bias(int64_t range) {
        if (range <= 0) {
            return 0;
        }
        const uint64_t span = static_cast<uint64_t>(2 * range + 1);
        return static_cast<int64_t>(below(span)) - range;
    }

    double unit_interval() {
        return static_cast<double>(next_u64() >> 11) * (1.0 / 9007199254740992.0);
    }

private:
    uint64_t state_;
};

} // namespace smq
