#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "kfifo/kfifo_span.hpp"

namespace kfifo_test {

struct TestCounters {
    int checks = 0;
    int failures = 0;
    const char* current_case = "";
};

inline TestCounters& counters() {
    static TestCounters instance;
    return instance;
}

inline void begin_case(const char* name) {
    counters().current_case = name;
    std::printf("[ RUN      ] %s\n", name);
}

inline void end_case() {
    if (counters().failures == 0) {
        std::printf("[       OK ] %s\n", counters().current_case);
    }
}

inline void report_failure(const char* expression, const char* file, int line) {
    ++counters().failures;
    std::printf("CHECK FAILED: %s\n  at %s:%d (case: %s)\n", expression, file,
                line, counters().current_case);
}

#define CHECK(expression)                                                     \
    do {                                                                      \
        ++kfifo_test::counters().checks;                                      \
        if (!(expression)) {                                                  \
            kfifo_test::report_failure(#expression, __FILE__, __LINE__);      \
        }                                                                     \
    } while (0)

inline int finish(const char* suite_name) {
    const TestCounters& c = counters();
    std::printf("\n%s: %d checks, %d failures\n", suite_name, c.checks,
                c.failures);
    return c.failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

// Deterministic xorshift32 so tests are reproducible without <random>.
class XorShift32 {
public:
    explicit XorShift32(std::uint32_t seed) : state_(seed == 0 ? 1 : seed) {}

    std::uint32_t next() noexcept {
        std::uint32_t x = state_;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        state_ = x;
        return x;
    }

    // Uniform value in [lo, hi] inclusive; hi >= lo.
    std::uint32_t range(std::uint32_t lo, std::uint32_t hi) noexcept {
        const std::uint32_t span = hi - lo + 1U;
        return lo + (next() % span);
    }

private:
    std::uint32_t state_;
};

namespace detail {

constexpr std::array<std::uint32_t, 256> make_crc_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256U; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) != 0 ? (0xEDB88320U ^ (crc >> 1)) : (crc >> 1);
        }
        table[i] = crc;
    }
    return table;
}

constexpr std::array<std::uint32_t, 256> kCrcTable = make_crc_table();

}  // namespace detail

// IEEE 802.3 CRC-32 (same polynomial as zlib/ethernet FCS), unreflected
// init/finalize handled via the standard ~0 bookends.
inline std::uint32_t crc32(const void* data, std::size_t length,
                           std::uint32_t crc = 0U) noexcept {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    crc = ~crc;
    for (std::size_t i = 0; i < length; ++i) {
        crc = detail::kCrcTable[(crc ^ bytes[i]) & 0xFFU] ^ (crc >> 8);
    }
    return ~crc;
}

inline void store_le32(std::byte* destination, std::uint32_t value) {
    destination[0] = static_cast<std::byte>(value & 0xFFU);
    destination[1] = static_cast<std::byte>((value >> 8) & 0xFFU);
    destination[2] = static_cast<std::byte>((value >> 16) & 0xFFU);
    destination[3] = static_cast<std::byte>((value >> 24) & 0xFFU);
}

inline std::uint32_t load_le32(const std::byte* source) {
    return static_cast<std::uint32_t>(source[0]) |
           (static_cast<std::uint32_t>(source[1]) << 8) |
           (static_cast<std::uint32_t>(source[2]) << 16) |
           (static_cast<std::uint32_t>(source[3]) << 24);
}

}  // namespace kfifo_test
