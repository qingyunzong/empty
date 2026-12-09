#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <stdexcept>
#include <span>
#include <string>
#include <vector>

#include "segment_journal/journal.hpp"
#include "segment_journal/sim_block_device.hpp"

namespace sj_test {

using sj::Journal;
using sj::JournalOptions;
using sj::SimBlockDevice;
using sj::SimOptions;

struct CheckFailure : std::runtime_error {
    explicit CheckFailure(const std::string& message)
        : std::runtime_error(message) {}
};

#define SJ_CHECK(condition)                                                  \
    do {                                                                     \
        if (!(condition)) {                                                  \
            throw sj_test::CheckFailure{std::string("SJ_CHECK failed: ") +   \
                                        #condition + " at " + __FILE__ +     \
                                        ":" + std::to_string(__LINE__)};     \
        }                                                                    \
    } while (0)

inline std::vector<JournalOptions> make_geometries() {
    return {
        JournalOptions{.slots_per_segment = 64, .segment_count = 16,
                       .slot_stride = 256},
        JournalOptions{.slots_per_segment = 8, .segment_count = 8,
                       .slot_stride = 128},
        JournalOptions{.slots_per_segment = 33, .segment_count = 5,
                       .slot_stride = 512},
    };
}

// 确定性载荷：每条记录内容完全由 seq 决定，恢复后可逐字节重算比对。
inline std::vector<uint8_t> expected_payload(uint64_t seq, uint32_t len) {
    std::vector<uint8_t> out(len);
    uint64_t state = seq * 0x9e3779b97f4a7c15ULL + 0xd1b54a32d192ed03ULL;
    for (uint32_t i = 0; i < len; ++i) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        out[i] = static_cast<uint8_t>(state ^ (state >> 32) ^ seq);
    }
    return out;
}

inline void fill_record(Journal& journal, uint64_t seq, uint32_t payload_len) {
    auto reservation = journal.reserve();
    SJ_CHECK(reservation.has_value());
    SJ_CHECK(reservation->seq == seq);
    std::vector<uint8_t> payload = expected_payload(seq, payload_len);
    SJ_CHECK(payload.size() <= reservation->payload_buffer.size());
    std::copy(payload.begin(), payload.end(),
              reservation->payload_buffer.begin());
    journal.commit(*reservation, payload_len);
}

// 校验恢复回调内容：seq 必须连续且载荷字节完全匹配。
struct PrefixValidator {
    uint32_t max_payload;
    uint64_t next = 0;

    void operator()(uint64_t seq, std::span<const uint8_t> payload) {
        SJ_CHECK(seq == next);
        std::vector<uint8_t> want = expected_payload(seq,
                                                     static_cast<uint32_t>(
                                                         payload.size()));
        SJ_CHECK(std::equal(want.begin(), want.end(), payload.begin()));
        ++next;
    }
};

inline SimBlockDevice make_device(const JournalOptions& options,
                                  uint64_t seed) {
    SimOptions sim{};
    sim.capacity =
        SimBlockDevice::required_bytes(Journal::required_bytes(options));
    sim.rng_seed = seed;
    return SimBlockDevice(sim);
}

}  // namespace sj_test
