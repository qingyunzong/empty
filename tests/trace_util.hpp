#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <list>
#include <unordered_map>
#include <vector>

#include "smq/policy.hpp"

namespace smq_test {

using namespace smq;

struct WorkloadConfig {
    uint64_t device_blocks = 8192;
    uint32_t cache_blocks = 512;
    uint32_t hot_universe = 1024;
    double zipf_alpha = 1.20;
    uint32_t zipf_phase_accesses = 20000;
    uint32_t rounds = 4;
    uint64_t seed = 0x123456789abcdef0ULL;
};

class LruCache {
public:
    explicit LruCache(std::size_t capacity) : capacity_(capacity) {}

    bool access(BlockId block) {
        auto found = positions_.find(block);
        if (found != positions_.end()) {
            order_.splice(order_.begin(), order_, found->second);
            return true;
        }

        order_.push_front(block);
        positions_[block] = order_.begin();
        if (order_.size() > capacity_) {
            const BlockId victim = order_.back();
            positions_.erase(victim);
            order_.pop_back();
        }
        return false;
    }

    std::size_t size() const { return order_.size(); }

private:
    std::size_t capacity_;
    std::list<BlockId> order_;
    std::unordered_map<BlockId, std::list<BlockId>::iterator> positions_;
};

struct TraceSegment {
    std::vector<BlockId> accesses;
    bool sequential_scan = false;
};

std::vector<BlockId> build_mixed_trace(const WorkloadConfig &workload);
std::vector<TraceSegment> build_mixed_segments(const WorkloadConfig &workload);
SmqConfig make_smq_config(const WorkloadConfig &workload);

struct ContentionConfig {
    uint32_t cache_blocks = 256;
    uint32_t hot_universe = 512;
    double zipf_alpha = 1.20;
    uint32_t zipf_batch_accesses = 256;
    uint32_t scan_batch_blocks = 2048;
    uint32_t cycles = 60;
    uint32_t region_blocks = 32;
    uint64_t seed = 0x517cc1b727220a95ULL;
};

struct ComparisonMetrics {
    uint64_t smq_zipf_hits = 0;
    uint64_t lru_zipf_hits = 0;
    uint64_t smq_scan_hits = 0;
    uint64_t lru_scan_hits = 0;
    uint64_t zipf_accesses = 0;
    uint64_t scan_accesses = 0;
    PolicyStats smq_stats{};
};

std::vector<TraceSegment> build_contention_segments(const ContentionConfig &config);
SmqConfig make_contention_smq_config(const ContentionConfig &config);
ComparisonMetrics run_contention_comparison(const ContentionConfig &config = ContentionConfig{});

inline double hit_ratio(uint64_t hits, std::size_t total) {
    return static_cast<double>(hits) / static_cast<double>(total);
}

} // namespace smq_test
