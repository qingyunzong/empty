#include "smbios_verify/smbios_verify.hpp"
#include "../tests/test_helpers.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

using namespace smbios_verify;
using namespace testutil;

namespace {

using Clock = std::chrono::steady_clock;

double seconds_since(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// Build a large, well-formed table whose strings are long enough to make the
// double-NUL scanner the dominant cost (worst realistic case).
std::vector<std::uint8_t> make_large_table(std::size_t target_bytes) {
    TableBuilder b;
    const std::string filler(96, 'x');
    std::size_t handle = 0;
    while (b.size() < target_bytes) {
        b.structure(static_cast<std::uint8_t>(1 + (handle % 10)),
                    static_cast<std::uint16_t>(handle), 0x1B,
                    {filler, filler + "-suffix"});
        ++handle;
    }
    b.structure(127, 0xFFFF, 4);
    return b.build();
}

int run(const std::vector<std::uint8_t>& table, double min_seconds,
        const char* label) {
    constexpr double kTargetGBs = 1.0; // 1000 MB/s requirement

    // Warm up.
    auto warm = verify_table(table.data(), table.size());
    if (!warm.ok()) {
        std::fprintf(stderr, "benchmark table invalid: %s\n",
                     error_message(warm.error));
        return 1;
    }

    // Best of several timed windows: transient frequency dips must not mask
    // sustained single-core throughput.
    constexpr int kWindows = 4;
    double best_gbps = 0.0;
    std::uint64_t checksum_acc = 0;
    std::size_t total_iterations = 0;
    for (int window = 0; window < kWindows; ++window) {
        std::size_t iterations = 0;
        const auto start = Clock::now();
        double elapsed = 0.0;
        do {
            const auto r = verify_table(table.data(), table.size());
            checksum_acc += r.structures + r.bytes_consumed;
            ++iterations;
            elapsed = seconds_since(start);
        } while (elapsed < min_seconds);
        total_iterations += iterations;
        const double gbps =
            (static_cast<double>(iterations) *
             static_cast<double>(table.size())) /
            (1024.0 * 1024.0 * 1024.0) / elapsed;
        if (gbps > best_gbps) {
            best_gbps = gbps;
        }
    }
    const double mbps = best_gbps * 1024.0;

    std::printf("%-22s size=%8zu B  iters=%8zu  %.1f MB/s  (%.2f GB/s best)\n",
                label, table.size(), total_iterations, mbps, best_gbps);

    // Keep the optimizer from discarding the work.
    if (checksum_acc == std::numeric_limits<std::uint64_t>::max()) {
        std::abort();
    }
    return best_gbps >= kTargetGBs ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    const double min_seconds = argc > 1 ? std::atof(argv[1]) : 1.0;

    int rc = 0;
    const auto small = make_large_table(4 * 1024);
    const auto medium = make_large_table(1 * 1024 * 1024);
    const auto large = make_large_table(16 * 1024 * 1024);

    rc |= run(small, min_seconds, "table 4 KiB");
    rc |= run(medium, min_seconds, "table 1 MiB");
    rc |= run(large, min_seconds, "table 16 MiB");

    // Full entry + table path. Count enforcement is off by default, so the
    // declared count is irrelevant to timing. The table fits the 16-bit size.
    const auto image_table = make_large_table(32 * 1024);
    const auto entry = make_entry_2x(
        static_cast<std::uint16_t>(image_table.size()), 1);
    std::vector<std::uint8_t> image = entry;
    image.insert(image.end(), image_table.begin(), image_table.end());

    std::uint64_t acc = 0;
    std::size_t iters = 0;
    const auto start = Clock::now();
    double elapsed = 0.0;
    do {
        const auto r = verify_contiguous_image(image.data(), image.size());
        acc += r.bytes_consumed;
        ++iters;
        elapsed = seconds_since(start);
    } while (elapsed < min_seconds);
    const double gbps =
        (static_cast<double>(iters) * static_cast<double>(image.size())) /
        (1024.0 * 1024.0 * 1024.0) / elapsed;
    std::printf("%-22s size=%8zu B  iters=%8zu  %.2f GB/s\n",
                "contiguous image 32 KiB", image.size(), iters, gbps);
    if (acc == std::numeric_limits<std::uint64_t>::max()) {
        std::abort();
    }
    rc |= (gbps >= 1.0 ? 0 : 1);

    std::printf(rc == 0 ? "RESULT pass (>= 1000 MB/s single core)\n"
                       : "RESULT FAIL (< 1000 MB/s)\n");
    return rc;
}
