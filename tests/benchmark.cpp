#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "f2fs_readonly/parser.h"
#include "test_image.h"

int main() {
    auto reader = f2fsro_test::make_benchmark_image();
    const size_t image_bytes = reader.bytes().size();

    f2fsro::Parser warmup;
    if (warmup.parse(reader) != f2fsro::ErrorCode::Ok) {
        std::fprintf(stderr, "benchmark image is invalid: %s block=%u "
                     "index=%u %s\n",
                     f2fsro::error_message(warmup.error().code),
                     warmup.error().block, warmup.error().index,
                     warmup.error().detail.c_str());
        return EXIT_FAILURE;
    }

    constexpr int runs = 32;
    std::vector<uint64_t> times;
    times.reserve(runs);
    for (int i = 0; i < runs; ++i) {
        f2fsro::Parser parser;
        const auto start = std::chrono::steady_clock::now();
        const auto code = parser.parse(reader);
        const auto end = std::chrono::steady_clock::now();
        if (code != f2fsro::ErrorCode::Ok) {
            std::fprintf(stderr, "benchmark parse failed: %s\n",
                         f2fsro::error_message(code));
            return EXIT_FAILURE;
        }
        times.push_back(static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - start)
                .count()));
    }
    std::sort(times.begin(), times.end());
    const uint64_t median_ns = times[runs / 2];
    const size_t heap = warmup.stats().parser_heap_bytes;

    std::printf("image_bytes=%zu image_mib=%.2f median_parse_ns=%llu "
                "median_parse_ms=%.3f parser_heap_bytes=%zu "
                "parser_heap_mib=%.2f block_reads=%llu\n",
                image_bytes,
                static_cast<double>(image_bytes) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(median_ns),
                static_cast<double>(median_ns) / 1.0e6,
                heap, static_cast<double>(heap) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(warmup.stats().block_reads));

    if (image_bytes != 128u * 1024u * 1024u ||
        median_ns > 120ull * 1000ull * 1000ull ||
        heap > 16ull * 1024ull * 1024ull) {
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
