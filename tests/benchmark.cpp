#include <iomanip>
#include <iostream>

#include "trace_util.hpp"

using namespace smq_test;

namespace {

double percent(uint64_t hits, uint64_t total) {
    return 100.0 * static_cast<double>(hits) / static_cast<double>(total);
}

} // namespace

int main() {
    const ContentionConfig config;
    const ComparisonMetrics metrics = run_contention_comparison(config);
    const uint64_t total_accesses = metrics.zipf_accesses + metrics.scan_accesses;
    const uint64_t smq_total_hits = metrics.smq_zipf_hits + metrics.smq_scan_hits;
    const uint64_t lru_total_hits = metrics.lru_zipf_hits + metrics.lru_scan_hits;

    std::cout << "SMQ vs LRU under Zipf hotspots plus repeated sequential scans\n";
    std::cout << "  cycles=" << config.cycles << " zipf_batch=" << config.zipf_batch_accesses
              << " scan_batch=" << config.scan_batch_blocks << " cache=" << config.cache_blocks << '\n';
    std::cout << "  Zipf   SMQ " << metrics.smq_zipf_hits << '/' << metrics.zipf_accesses << " ("
              << std::fixed << std::setprecision(2) << percent(metrics.smq_zipf_hits, metrics.zipf_accesses)
              << "%)  LRU " << metrics.lru_zipf_hits << '/' << metrics.zipf_accesses << " ("
              << percent(metrics.lru_zipf_hits, metrics.zipf_accesses) << "%)\n";
    std::cout << "  Scan   SMQ " << metrics.smq_scan_hits << '/' << metrics.scan_accesses << " ("
              << percent(metrics.smq_scan_hits, metrics.scan_accesses) << "%)  LRU "
              << metrics.lru_scan_hits << '/' << metrics.scan_accesses << " ("
              << percent(metrics.lru_scan_hits, metrics.scan_accesses) << "%)\n";
    std::cout << "  Total  SMQ " << smq_total_hits << '/' << total_accesses << " ("
              << percent(smq_total_hits, total_accesses) << "%)  LRU " << lru_total_hits << '/'
              << total_accesses << " (" << percent(lru_total_hits, total_accesses) << "%)\n";
    std::cout << "  SMQ promotions=" << metrics.smq_stats.promotions
              << " demotions=" << metrics.smq_stats.demotions
              << " scan_bypasses=" << metrics.smq_stats.scan_bypasses << '\n';

    bool ok = true;
    if (metrics.smq_zipf_hits <= metrics.lru_zipf_hits * 120U / 100U) {
        std::cerr << "SMQ Zipf hit count is not at least 20% above LRU\n";
        ok = false;
    }
    if (percent(metrics.smq_zipf_hits, metrics.zipf_accesses) <
        percent(metrics.lru_zipf_hits, metrics.zipf_accesses) + 15.0) {
        std::cerr << "SMQ Zipf hit-rate advantage is below 15 percentage points\n";
        ok = false;
    }
    if (smq_total_hits <= lru_total_hits * 140U / 100U) {
        std::cerr << "SMQ total hit count is not at least 40% above LRU\n";
        ok = false;
    }
    return ok ? 0 : 1;
}
