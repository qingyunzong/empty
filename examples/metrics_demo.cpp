// Minimal embedding example: lock-free latency collection from worker
// threads, periodic merge, and a time-decayed sliding window.
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "ddsketch/ddsketch_all.hpp"

using namespace ddsketch;

int main() {
    constexpr double alpha = 0.01;

    // Lock-free multi-threaded writer; one shard per worker thread.
    ShardedDDSketch collector(alpha, /*shard_count=*/4,
                              /*max_bins_per_shard=*/2048,
                              FoldMode::TowardLow);

    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&collector, t] {
            unsigned long long state = 0x9e3779b97f4a7c15ULL + t;
            auto next = [&] {
                unsigned long long x = state;
                x ^= x >> 12;
                x ^= x << 25;
                x ^= x >> 27;
                state = x;
                return x * 0x2545F4914F6CDD1DULL;
            };
            for (int i = 0; i < 10000; ++i) {
                // Latencies spanning microseconds to ~seconds.
                const double latency_us =
                    1.0 + static_cast<double>(next() % 1000000);
                collector.record(latency_us);
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }

    DDSketch snapshot = collector.merge();
    std::printf("samples=%lld p50=%.1fus p99=%.1fus p999=%.1fus\n",
                static_cast<long long>(snapshot.total_count()),
                snapshot.quantile(0.50),
                snapshot.quantile(0.99),
                snapshot.quantile(0.999));

    // Time-decayed window: 10 one-second slices, half-life style decay.
    DecayingWindow window(alpha, /*window_slices=*/10,
                          /*slice_seconds=*/1.0,
                          /*decay_lambda=*/0.2);
    for (int i = 0; i < 1000; ++i) {
        window.record(100.0 + static_cast<double>(i), 0.5);
        window.record(1000.0 + static_cast<double>(i), 5.5);
    }
    std::printf("decayed retained=%lld p90=%.1f\n",
                static_cast<long long>(window.retained_count()),
                window.quantile(0.90, 6.0));
    return 0;
}
