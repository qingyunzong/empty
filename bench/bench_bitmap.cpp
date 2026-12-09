#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "mdverify/mdverify.hpp"
#include "../tests/test_util.hpp"

using namespace mdv;
using namespace mdvtest;

namespace {

template <typename Clock = std::chrono::steady_clock>
class Stopwatch {
public:
    void start() { start_ = Clock::now(); }
    double elapsed_ms() const {
        const auto end = Clock::now();
        return std::chrono::duration<double, std::milli>(end - start_).count();
    }

private:
    typename Clock::time_point start_{};
};

int run_case(const char* label, std::size_t chunks,
             const std::vector<std::size_t>& set_chunks, bool v4) {
    Bytes image = v4 ? build_v4_bitmap(chunks, set_chunks)
                     : build_v3_bitmap(chunks, set_chunks);
    BitmapParseOptions options;
    options.collect_indices = true;

    constexpr int kIterations = 50;
    Stopwatch watch;
    watch.start();
    std::size_t checksum = 0;
    for (int iteration = 0; iteration < kIterations; ++iteration) {
        auto result = parse_bitmap(image, options);
        if (!result.ok()) {
            std::fprintf(stderr, "benchmark parse failed: %s\n",
                         result.error().message.c_str());
            return 2;
        }
        checksum += result.value().set_bits;
    }
    const double total_ms = watch.elapsed_ms();
    const double per_call_ms = total_ms / kIterations;
    std::printf("%-28s chunks=%-9zu set=%-7zu avg=%.4f ms (50 runs, %s)\n",
                label, chunks, set_chunks.size(), per_call_ms,
                v4 ? "v4" : "v3");

    // The required service level: single-core 10k-chunk scan under 20 ms.
    if (chunks == 10000 && per_call_ms >= 20.0) {
        std::fprintf(stderr,
                     "PERFORMANCE REGRESSION: 10k scan took %.4f ms\n",
                     per_call_ms);
        return 1;
    }
    if (checksum !=
        static_cast<std::size_t>(kIterations) * set_chunks.size()) {
        return 3;
    }
    return 0;
}

} // namespace

int main() {
    std::vector<std::size_t> dense;
    for (std::size_t i = 0; i < 10000; i += 2) dense.push_back(i);
    std::vector<std::size_t> sparse = {0, 1, 7, 9999};
    std::vector<std::size_t> million_dense;
    million_dense.reserve(500000);
    for (std::size_t i = 0; i < 1000000; i += 2) million_dense.push_back(i);

    int rc = 0;
    rc |= run_case("10k sparse v3", 10000, sparse, false);
    rc |= run_case("10k dense v3", 10000, dense, false);
    rc |= run_case("10k sparse v4", 10000, sparse, true);
    rc |= run_case("1M dense v3", 1000000, million_dense, false);
    // A single-level v4 index holds 1023 counter blocks * 512 chunks; keep
    // the large v4 case inside that on-disk pointer capacity.
    rc |= run_case("400k sparse v4", 400000, sparse, true);
    if (rc == 0) std::puts("all bitmap scan budgets met");
    return rc;
}
