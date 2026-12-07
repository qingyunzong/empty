#include "ddsketch/sharded_ddsketch.hpp"

#include <chrono>
#include <stdexcept>
#include <thread>

namespace ddsketch {

namespace {

void acquire_lock(std::atomic<unsigned int>& lock) {
    unsigned int expected = 0;
    int backoff = 0;
    while (!lock.compare_exchange_weak(
        expected, 1, std::memory_order_acq_rel,
        std::memory_order_acquire)) {
        expected = 0;
        if (backoff < 10) {
            ++backoff;
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(
                std::chrono::microseconds(10));
        }
    }
}

}  // namespace

ShardedDDSketch::Shard::Shard(const LogMapping& mapping, int max_bins,
                              FoldMode fold_mode)
    : sketch(mapping, max_bins, fold_mode) {}

ShardedDDSketch::ShardedDDSketch(double alpha, int shard_count,
                                 int max_bins_per_shard, FoldMode fold_mode,
                                 double min_indexable)
    : mapping_(alpha, min_indexable),
      fold_mode_(fold_mode),
      max_bins_per_shard_(max_bins_per_shard) {
    if (shard_count <= 0) {
        throw std::invalid_argument("shard_count must be positive");
    }
    shards_.reserve(static_cast<std::size_t>(shard_count));
    for (int i = 0; i < shard_count; ++i) {
        shards_.push_back(
            std::make_unique<Shard>(mapping_, max_bins_per_shard, fold_mode_));
    }
}

ShardedDDSketch::~ShardedDDSketch() = default;

ShardedDDSketch::Shard* ShardedDDSketch::current_shard() {
    static thread_local ShardedDDSketch* tls_owner = nullptr;
    static thread_local Shard* tls_shard = nullptr;

    if (tls_owner == this && tls_shard != nullptr) {
        return tls_shard;
    }

    const unsigned int capacity =
        static_cast<unsigned int>(shards_.size());
    const unsigned int index =
        next_index_.fetch_add(1, std::memory_order_acq_rel);
    if (index >= capacity) {
        next_index_.store(capacity, std::memory_order_release);
        throw std::runtime_error(
            "ShardedDDSketch shard capacity exhausted; raise shard_count");
    }
    tls_owner = this;
    tls_shard = shards_[index].get();
    return tls_shard;
}

void ShardedDDSketch::record(double value) {
    Shard* shard = current_shard();

    acquire_lock(shard->lock);
    shard->sketch.record(value);
    shard->lock.store(0, std::memory_order_release);
    total_count_.fetch_add(1, std::memory_order_relaxed);
}

void ShardedDDSketch::drain_shard(Shard& shard, DDSketch& target) const {
    acquire_lock(shard.lock);
    target.merge(shard.sketch);
    shard.sketch.clear();
    shard.lock.store(0, std::memory_order_release);
}

DDSketch ShardedDDSketch::merge() const {
    const int lossless_bins =
        static_cast<int>(shards_.size()) * max_bins_per_shard_;
    DDSketch accumulator(mapping_, lossless_bins, fold_mode_);
    merge_into(accumulator);
    return accumulator;
}

void ShardedDDSketch::merge_into(DDSketch& target) const {
    for (auto& shard : shards_) {
        drain_shard(*shard, target);
    }
}

}  // namespace ddsketch
