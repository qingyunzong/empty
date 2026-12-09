#include "../tests/test_support.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <thread>

#if defined(__linux__)
#include <sched.h>
#include <unistd.h>
#endif

using clock_type = std::chrono::steady_clock;
using namespace sparse_verify;
using namespace sparse_verify::test;

namespace {

void pin_single_core() {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    sched_setaffinity(0, sizeof(set), &set);
#endif
}

double median_ms(std::vector<double> samples) {
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

template <typename Fn>
double run_benchmark(const char* label, Fn&& fn, int iterations) {
    for (int warmup = 0; warmup < 5; ++warmup) {
        fn();
    }
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(iterations));
    for (int i = 0; i < iterations; ++i) {
        const auto start = clock_type::now();
        fn();
        const auto end = clock_type::now();
        samples.push_back(
            std::chrono::duration<double, std::milli>(end - start).count());
    }
    const double median = median_ms(std::move(samples));
    if (median < 0.1) {
        std::printf("%-34s median %8.4f ms (%.1f us) over %d runs\n", label,
                    median, median * 1000.0, iterations);
    } else {
        std::printf("%-34s median %8.3f ms over %d runs\n", label, median,
                    iterations);
    }
    return median;
}

}  // namespace

int main() {
    pin_single_core();

    constexpr std::uint32_t kBlockSize = 4096u;
    constexpr std::uint32_t kRawGroups = 16u;       // 100 MiB RAW payload
    constexpr std::uint32_t kGroupBlocks = 1600u;   // 6.25 MiB per group
    constexpr std::uint32_t kDontCarePerGroup = 4000u;

    ImageBuilder builder(kBlockSize);
    std::uint32_t seed = 1;
    for (std::uint32_t group = 0; group < kRawGroups; ++group) {
        builder.raw_blocks(kGroupBlocks, seed++);
        builder.dont_care(kDontCarePerGroup);
    }
    auto image = builder.build();
    constexpr std::uint32_t kTotalBlocks =
        kRawGroups * (kGroupBlocks + kDontCarePerGroup);
    const double output_mib =
        static_cast<double>(kTotalBlocks) * kBlockSize /
        (1024.0 * 1024.0);

    std::printf("sparse image: %zu file bytes, %u output blocks (%.0f MiB)\n",
                image.size(), kTotalBlocks, output_mib);

    const auto memory_index = [&] {
        const VerifyResult result = verify_bytes(as_bytes(image));
        if (!result.ok()) {
            std::fputs("memory index scan reported invalid image\n", stderr);
            std::exit(2);
        }
        return result;
    };
    const double memory_ms =
        run_benchmark("memory index-only scan", memory_index, 100);

    VerifyOptions crc_options;
    crc_options.verify_crc = true;
    const double crc_ms = run_benchmark(
        "memory index + full CRC32 scan",
        [&] {
            const VerifyResult result =
                verify_bytes(as_bytes(image), crc_options);
            if (!result.ok()) {
                std::fputs("CRC scan reported invalid image\n", stderr);
                std::exit(2);
            }
        },
        10);

    const auto path =
        std::filesystem::temp_directory_path() / "sparse_verify_bench.img";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(image.data()),
                  static_cast<std::streamsize>(image.size()));
    }
    const double file_ms = run_benchmark(
        "FileReader streaming index scan",
        [&] {
            FileReader reader(path.string().c_str());
            const VerifyResult result = verify(reader);
            if (!result.ok()) {
                std::fputs("file index scan reported invalid image\n",
                           stderr);
                std::exit(2);
            }
        },
        30);
    std::filesystem::remove(path);

    const VerifyResult observed = memory_index();
    std::printf("verifier working buffer peak: %zu bytes\n",
                observed.buffer_bytes_used);

    constexpr double kBudgetMs = 12.0;
    const bool passed = memory_ms < kBudgetMs;
    std::printf("\nindex-scan budget (<%.1f ms): %s (%.3f ms)\n", kBudgetMs,
                passed ? "PASS" : "FAIL", memory_ms);
    std::printf("reference timings: crc=%.3f ms, file-stream=%.3f ms\n",
                crc_ms, file_ms);
    return passed ? 0 : 1;
}
