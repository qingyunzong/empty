#include "trace_util.hpp"

namespace smq_test {

std::vector<BlockId> build_mixed_trace(const WorkloadConfig &workload) {
    std::vector<TraceSegment> segments = build_mixed_segments(workload);
    std::vector<BlockId> trace;
    std::size_t total = 0;
    for (const TraceSegment &segment : segments) {
        total += segment.accesses.size();
    }
    trace.reserve(total);
    for (TraceSegment &segment : segments) {
        trace.insert(trace.end(), segment.accesses.begin(), segment.accesses.end());
    }
    return trace;
}

std::vector<TraceSegment> build_mixed_segments(const WorkloadConfig &workload) {
    DeterministicRng rng(workload.seed);
    std::vector<double> cdf(workload.hot_universe);
    double cumulative = 0.0;
    for (uint32_t rank = 1; rank <= workload.hot_universe; ++rank) {
        cumulative += std::pow(static_cast<double>(rank), -workload.zipf_alpha);
        cdf[static_cast<std::size_t>(rank - 1U)] = cumulative;
    }
    for (double &value : cdf) {
        value /= cumulative;
    }

    std::vector<TraceSegment> segments;
    segments.reserve(static_cast<std::size_t>(workload.rounds) * 2U);
    for (uint32_t round = 0; round < workload.rounds; ++round) {
        TraceSegment zipf_segment;
        zipf_segment.sequential_scan = false;
        zipf_segment.accesses.reserve(workload.zipf_phase_accesses);
        for (uint32_t i = 0; i < workload.zipf_phase_accesses; ++i) {
            const double sample = rng.unit_interval();
            auto position = std::lower_bound(cdf.begin(), cdf.end(), sample);
            if (position == cdf.end()) {
                position = cdf.end() - 1;
            }
            const std::size_t rank_index = static_cast<std::size_t>(position - cdf.begin());
            zipf_segment.accesses.push_back(static_cast<BlockId>(rank_index));
        }
        segments.push_back(std::move(zipf_segment));

        TraceSegment scan_segment;
        scan_segment.sequential_scan = true;
        scan_segment.accesses.reserve(static_cast<std::size_t>(workload.device_blocks));
        for (BlockId block = 0; block < workload.device_blocks; ++block) {
            scan_segment.accesses.push_back(block);
        }
        segments.push_back(std::move(scan_segment));
    }
    return segments;
}

SmqConfig make_smq_config(const WorkloadConfig &workload) {
    SmqConfig config;
    config.cache_blocks = workload.cache_blocks;
    config.hotspot_slots = workload.cache_blocks * 2U;
    config.region_blocks = 64;
    config.aging_period_accesses = 512;
    config.decay_percent = 50;
    config.score_quantum = 128;
    config.access_score = 256;
    config.promotion_level = 8;
    config.promotion_min_region_hits = 64;
    config.promotion_budget_per_epoch = 256;
    config.scan_threshold = 64;
    config.scan_cooldown_epochs = 4;
    config.jitter_range = 64;
    config.rng_seed = workload.seed ^ 0x517cc1b727220a95ULL;
    return config;
}

std::vector<TraceSegment> build_contention_segments(const ContentionConfig &config) {
    DeterministicRng rng(config.seed);
    std::vector<double> cdf(config.hot_universe);
    double cumulative = 0.0;
    for (uint32_t rank = 1; rank <= config.hot_universe; ++rank) {
        cumulative += std::pow(static_cast<double>(rank), -config.zipf_alpha);
        cdf[static_cast<std::size_t>(rank - 1U)] = cumulative;
    }
    for (double &value : cdf) {
        value /= cumulative;
    }

    std::vector<TraceSegment> segments;
    segments.reserve(static_cast<std::size_t>(config.cycles) * 2U);
    for (uint32_t cycle = 0; cycle < config.cycles; ++cycle) {
        TraceSegment zipf_segment;
        zipf_segment.sequential_scan = false;
        zipf_segment.accesses.reserve(config.zipf_batch_accesses);
        for (uint32_t i = 0; i < config.zipf_batch_accesses; ++i) {
            const double sample = rng.unit_interval();
            auto position = std::lower_bound(cdf.begin(), cdf.end(), sample);
            if (position == cdf.end()) {
                position = cdf.end() - 1;
            }
            const std::size_t rank_index = static_cast<std::size_t>(position - cdf.begin());
            zipf_segment.accesses.push_back(static_cast<BlockId>(rank_index));
        }
        segments.push_back(std::move(zipf_segment));

        TraceSegment scan_segment;
        scan_segment.sequential_scan = true;
        scan_segment.accesses.reserve(config.scan_batch_blocks);
        for (BlockId block = 0; block < static_cast<BlockId>(config.scan_batch_blocks); ++block) {
            scan_segment.accesses.push_back(block);
        }
        segments.push_back(std::move(scan_segment));
    }
    return segments;
}

SmqConfig make_contention_smq_config(const ContentionConfig &config) {
    SmqConfig policy;
    policy.cache_blocks = config.cache_blocks;
    policy.hotspot_slots = config.cache_blocks * 2U;
    policy.region_blocks = config.region_blocks;
    policy.aging_period_accesses = 8192;
    policy.decay_percent = 75;
    policy.score_quantum = 128;
    policy.access_score = 256;
    policy.promotion_level = 0;
    policy.promotion_min_region_hits = 1;
    policy.promotion_budget_per_epoch = 4096;
    policy.scan_threshold = 32;
    policy.scan_cooldown_epochs = 2;
    policy.scan_cooldown_accesses = 128;
    policy.jitter_range = 32;
    policy.rng_seed = config.seed ^ 0x517cc1b727220a95ULL;
    return policy;
}

ComparisonMetrics run_contention_comparison(const ContentionConfig &config) {
    const std::vector<TraceSegment> segments = build_contention_segments(config);
    SmqPolicy smq(make_contention_smq_config(config));
    LruCache lru(config.cache_blocks);

    ComparisonMetrics metrics;
    for (const TraceSegment &segment : segments) {
        for (BlockId block : segment.accesses) {
            const bool smq_hit = smq.simulate_read(block);
            const bool lru_hit = lru.access(block);
            if (segment.sequential_scan) {
                ++metrics.scan_accesses;
                metrics.smq_scan_hits += static_cast<uint64_t>(smq_hit);
                metrics.lru_scan_hits += static_cast<uint64_t>(lru_hit);
            } else {
                ++metrics.zipf_accesses;
                metrics.smq_zipf_hits += static_cast<uint64_t>(smq_hit);
                metrics.lru_zipf_hits += static_cast<uint64_t>(lru_hit);
            }
        }
    }
    metrics.smq_stats = smq.stats();
    return metrics;
}

} // namespace smq_test
