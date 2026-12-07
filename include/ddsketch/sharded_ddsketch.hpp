#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "ddsketch/ddsketch.hpp"

namespace ddsketch {

// Lock-free multi-threaded DDSketch writer.
//
// Each registering worker thread owns one shard (an independent slot), so the
// record() hot path never takes a mutex and never touches another thread's
// data. A shard is a single sketch guarded by an atomic lock word: writers
// acquire it with a CAS retry loop (no syscall, no kernel blocking), and the
// merger swaps ownership the same way before draining the sketch. This is
// lock-free on the request path and cannot deadlock.
class ShardedDDSketch {
public:
    explicit ShardedDDSketch(
        double alpha,
        int shard_count = 64,
        int max_bins_per_shard = 2048,
        FoldMode fold_mode = FoldMode::TowardLow,
        double min_indexable = LogMapping::kDefaultMinIndexable);

    ~ShardedDDSketch();

    ShardedDDSketch(const ShardedDDSketch&) = delete;
    ShardedDDSketch& operator=(const ShardedDDSketch&) = delete;

    // Lock-free sample insertion from a worker thread. The calling thread
    // registers its own shard on first use; throws std::runtime_error once
    // all shard slots are taken.
    void record(double value);

    // Drains every shard buffer and returns a lossless merged sketch. The
    // returned store is sized so that no folding occurs during the merge.
    DDSketch merge() const;

    // Drains every shard buffer and folds the data into the supplied sketch,
    // which must share this writer's precision and fold mode.
    void merge_into(DDSketch& target) const;

    std::int64_t total_count() const noexcept {
        return total_count_.load(std::memory_order_relaxed);
    }

    int shard_capacity() const noexcept {
        return static_cast<int>(shards_.size());
    }

    int registered_shards() const noexcept {
        return next_index_.load(std::memory_order_acquire);
    }

    double alpha() const noexcept { return mapping_.alpha(); }
    FoldMode fold_mode() const noexcept { return fold_mode_; }
    const LogMapping& mapping() const noexcept { return mapping_; }

private:
    struct Shard {
        explicit Shard(const LogMapping& mapping, int max_bins,
                       FoldMode fold_mode);

        DDSketch sketch;
        std::atomic<unsigned int> lock{0};
    };

    Shard* current_shard();
    void drain_shard(Shard& shard, DDSketch& target) const;

    LogMapping mapping_;
    FoldMode fold_mode_;
    int max_bins_per_shard_;
    std::vector<std::unique_ptr<Shard>> shards_;
    std::atomic<unsigned int> next_index_{0};
    std::atomic<std::int64_t> total_count_{0};
};

}  // namespace ddsketch
