#include "enip/enip.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace {
volatile std::uint64_t g_validation_guard = 1;
}

extern "C" {
#if defined(__GNUC__)
[[gnu::noinline]]
#endif
std::uint64_t run_validation_workload(const std::uint8_t* data, std::size_t size) {
    const auto summary = enip::validate_stream_fast(std::span<const std::uint8_t>(data, size));
    if (summary.status != enip::ParseStatus::ok || summary.bytes_consumed != size) {
        std::abort();
    }
    return summary.frames + summary.bytes_consumed + static_cast<std::uint64_t>(summary.status) +
           static_cast<std::uint64_t>(data[g_validation_guard & 1U]);
}

#if defined(__GNUC__)
[[gnu::noinline]]
#endif
std::uint64_t run_touch_workload(const std::uint8_t* data, std::size_t size) {
    const auto summary = enip::validate_stream_fast(std::span<const std::uint8_t>(data, size));
    if (summary.status != enip::ParseStatus::ok || summary.bytes_consumed != size) {
        std::abort();
    }

    std::uint64_t checksum = summary.frames;
    for (std::size_t offset = 0; offset < size; ++offset) {
        checksum = (checksum * 1099511628211ULL) ^ static_cast<std::uint64_t>(data[offset]);
    }
    return checksum;
}
}
