#include "enip/enip.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <span>
#include <vector>

namespace {

void put_be16(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 1] = static_cast<std::uint8_t>(value);
}

void put_be32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        bytes[offset++] = static_cast<std::uint8_t>(value >> shift);
    }
}

void put_be64(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        bytes[offset++] = static_cast<std::uint8_t>(value >> shift);
    }
}

void append_be16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 8));
    bytes.push_back(static_cast<std::uint8_t>(value));
}

std::vector<std::uint8_t> make_rr_frame(std::size_t cip_length) {
    if (cip_length > 65481) {
        std::fprintf(stderr, "unsupported CIP benchmark length: %zu\n", cip_length);
        std::exit(2);
    }

    std::vector<std::uint8_t> cpf;
    append_be16(cpf, 2);
    append_be16(cpf, static_cast<std::uint16_t>(enip::CpfItemType::null_address));
    append_be16(cpf, 0);
    append_be16(cpf, static_cast<std::uint16_t>(enip::CpfItemType::unconnected_data));
    append_be16(cpf, static_cast<std::uint16_t>(cip_length));
    cpf.resize(cpf.size() + cip_length, 0xa5);

    std::vector<std::uint8_t> payload(6, 0);
    put_be16(payload, 4, 5000);
    payload.insert(payload.end(), cpf.begin(), cpf.end());

    std::vector<std::uint8_t> frame(24, 0);
    put_be16(frame, 0, static_cast<std::uint16_t>(enip::Command::send_rr_data));
    put_be16(frame, 2, static_cast<std::uint16_t>(payload.size()));
    put_be32(frame, 4, 1);
    put_be64(frame, 12, 0x123456789abcdef0ULL);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

std::vector<std::uint8_t> repeat_exact(const std::vector<std::uint8_t>& frame, std::size_t frame_count) {
    std::vector<std::uint8_t> stream;
    stream.reserve(frame.size() * frame_count);
    for (std::size_t index = 0; index < frame_count; ++index) {
        stream.insert(stream.end(), frame.begin(), frame.end());
    }
    return stream;
}

extern "C" std::uint64_t run_validation_workload(const std::uint8_t* data, std::size_t size);
extern "C" std::uint64_t run_touch_workload(const std::uint8_t* data, std::size_t size);

#if defined(__GNUC__)
void compiler_barrier() {
    asm volatile("" : : : "memory");
}
#else
void compiler_barrier() {}
#endif

using Workload = std::uint64_t (*)(const std::uint8_t*, std::size_t);

void run_case(
    const char* name,
    const std::vector<std::uint8_t>& stream,
    std::uint64_t fixed_iterations,
    Workload workload
) {
    const auto preflight = enip::validate_stream(stream);
    if (preflight.status != enip::ParseStatus::ok || preflight.frames == 0 ||
        preflight.bytes_consumed != stream.size()) {
        std::fprintf(stderr, "invalid benchmark stream: status=%d frames=%zu consumed=%zu size=%zu\n",
                     static_cast<int>(preflight.status), preflight.frames,
                     preflight.bytes_consumed, stream.size());
        std::exit(2);
    }

    using clock = std::chrono::steady_clock;
    std::uint64_t sink = 0;
    sink += workload(stream.data(), stream.size());
    const auto start = clock::now();
    for (std::uint64_t iteration = 0; iteration < fixed_iterations; ++iteration) {
        compiler_barrier();
        sink += workload(stream.data(), stream.size());
        compiler_barrier();
    }
    const auto elapsed = std::chrono::duration<double>(clock::now() - start).count();
    const double bytes_per_second =
        static_cast<double>(stream.size()) * static_cast<double>(fixed_iterations) / elapsed;
    std::printf("%-24s %10.2f MiB/s (%12.2f MB/s), sink=%llu\n",
                name,
                bytes_per_second / (1024.0 * 1024.0),
                bytes_per_second / 1'000'000.0,
                static_cast<unsigned long long>(sink));
    std::printf("  iterations=%llu elapsed=%.6f stream=%zu\n",
                static_cast<unsigned long long>(fixed_iterations), elapsed, stream.size());
}

}  // namespace

int main() {
    constexpr std::size_t stream_size = 128ull * 1024ull * 1024ull;
    const auto small_frame = make_rr_frame(64);
    const auto max_frame = make_rr_frame(65481);

    const auto small_stream = repeat_exact(small_frame, stream_size / small_frame.size());
    const auto max_stream = repeat_exact(max_frame, stream_size / max_frame.size());

    run_case("small-frames", small_stream, 4, run_validation_workload);
    run_case("max-frames-metadata", max_stream, 4, run_validation_workload);
    run_case("max-frames-touched", max_stream, 1, run_touch_workload);
    return 0;
}
