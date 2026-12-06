#pragma once

#include "bcache/bucket_table.hpp"
#include "bcache/types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

namespace bcache {

using EvictionHook = std::function<void(BucketId)>;

class PriorityMinHeap {
public:
    struct Node {
        uint16_t priority = 0;
        BucketId bucket = kInvalidBucket;
    };

    explicit PriorityMinHeap(uint32_t bucket_count)
        : positions_(static_cast<size_t>(bucket_count), kInvalidPosition) {}

    bool empty() const noexcept {
        return heap_.empty();
    }

    size_t size() const noexcept {
        return heap_.size();
    }

    bool contains(BucketId bucket) const noexcept {
        return bucket < positions_.size() && positions_[bucket] != kInvalidPosition;
    }

    BucketId front_bucket() const {
        if (heap_.empty()) {
            throw BcacheError("priority heap is empty");
        }
        return heap_.front().bucket;
    }

    uint16_t front_priority() const {
        if (heap_.empty()) {
            throw BcacheError("priority heap is empty");
        }
        return heap_.front().priority;
    }

    void push(BucketId bucket, uint16_t priority) {
        if (contains(bucket)) {
            set_priority(bucket, priority);
            return;
        }
        const size_t position = heap_.size();
        heap_.push_back(Node{priority, bucket});
        positions_[bucket] = position;
        sift_up(position);
    }

    BucketId pop_front() {
        const BucketId bucket = front_bucket();
        erase(bucket);
        return bucket;
    }

    void erase(BucketId bucket) {
        if (!contains(bucket)) {
            return;
        }
        const size_t position = positions_[bucket];
        const size_t last_position = heap_.size() - 1;
        const BucketId last_bucket = heap_[last_position].bucket;
        heap_[position] = heap_[last_position];
        positions_[last_bucket] = position;
        heap_.pop_back();
        positions_[bucket] = kInvalidPosition;

        if (position < heap_.size()) {
            sift_up(position);
            sift_down(positions_[last_bucket]);
        }
    }

    void set_priority(BucketId bucket, uint16_t priority) {
        if (!contains(bucket)) {
            push(bucket, priority);
            return;
        }
        const size_t position = positions_[bucket];
        heap_[position].priority = priority;
        sift_up(position);
        sift_down(positions_[bucket]);
    }

private:
    static constexpr size_t kInvalidPosition = std::numeric_limits<size_t>::max();

    std::vector<Node> heap_;
    std::vector<size_t> positions_;

    static bool less_node(const Node& left, const Node& right) noexcept {
        if (left.priority != right.priority) {
            return left.priority < right.priority;
        }
        return left.bucket < right.bucket;
    }

    void swap_nodes(size_t left, size_t right) {
        std::swap(heap_[left], heap_[right]);
        positions_[heap_[left].bucket] = left;
        positions_[heap_[right].bucket] = right;
    }

    void sift_up(size_t position) {
        while (position > 0) {
            const size_t parent = (position - 1) / 2;
            if (!less_node(heap_[position], heap_[parent])) {
                break;
            }
            swap_nodes(position, parent);
            position = parent;
        }
    }

    void sift_down(size_t position) {
        const size_t heap_size = heap_.size();
        while (true) {
            const size_t left = position * 2 + 1;
            const size_t right = left + 1;
            size_t smallest = position;
            if (left < heap_size && less_node(heap_[left], heap_[smallest])) {
                smallest = left;
            }
            if (right < heap_size && less_node(heap_[right], heap_[smallest])) {
                smallest = right;
            }
            if (smallest == position) {
                break;
            }
            swap_nodes(position, smallest);
            position = smallest;
        }
    }
};

template <typename Generation>
class PriorityBucketAllocator {
public:
    explicit PriorityBucketAllocator(uint32_t bucket_count,
                                     Generation wrap_margin = static_cast<Generation>(8))
        : table_(bucket_count, wrap_margin), clean_heap_(bucket_count) {
        free_buckets_.reserve(bucket_count);
        for (uint32_t id = bucket_count; id > 0; --id) {
            free_buckets_.push_back(static_cast<BucketId>(id - 1));
        }
    }

    BucketTable<Generation>& table() noexcept {
        return table_;
    }

    const BucketTable<Generation>& table() const noexcept {
        return table_;
    }

    size_t free_count() const noexcept {
        return free_buckets_.size();
    }

    size_t clean_count() const noexcept {
        return clean_heap_.size();
    }

    BucketId lowest_priority_clean_bucket() const {
        return clean_heap_.front_bucket();
    }

    BucketId acquire(const EvictionHook& before_evict = {}) {
        if (!free_buckets_.empty()) {
            const BucketId id = free_buckets_.back();
            free_buckets_.pop_back();
            initialize_allocated(id);
            return id;
        }

        if (clean_heap_.empty()) {
            return kInvalidBucket;
        }

        const BucketId victim = clean_heap_.front_bucket();
        if (before_evict) {
            before_evict(victim);
        }
        evict(victim);
        if (free_buckets_.back() != victim) {
            throw BcacheError("evicted bucket was not returned to free list");
        }
        free_buckets_.pop_back();
        initialize_allocated(victim);
        return victim;
    }

    void mark_dirty(BucketId id, uint64_t dirty_bytes) {
        BucketState<Generation>& state = table_[id];
        if (!state.dirty) {
            state.dirty = true;
            clean_heap_.erase(id);
        }
        state.dirty_bytes = dirty_bytes;
    }

    void mark_clean(BucketId id) {
        BucketState<Generation>& state = table_[id];
        state.dirty = false;
        state.dirty_bytes = 0;
        if (!clean_heap_.contains(id)) {
            clean_heap_.push(id, state.priority);
        }
    }

    void touch(BucketId id) {
        table_.refresh_priority(id);
        if (clean_heap_.contains(id)) {
            clean_heap_.set_priority(id, kMaximumPriority);
        }
    }

    void decay_priorities(uint16_t step) {
        for (uint32_t id = 0; id < table_.count(); ++id) {
            BucketState<Generation>& state = table_[id];
            if (!state.allocated) {
                continue;
            }
            table_.decay_priority(id, step);
            if (clean_heap_.contains(id)) {
                clean_heap_.set_priority(id, state.priority);
            }
        }
    }

    void evict(BucketId id) {
        BucketState<Generation>& state = table_[id];
        if (!state.allocated) {
            throw BcacheError("cannot evict an unallocated bucket");
        }
        if (state.dirty || state.dirty_bytes != 0) {
            throw BcacheError("refusing to evict a bucket containing dirty data");
        }

        clean_heap_.erase(id);
        table_.advance_generation(id);
        table_.reset_runtime(id);
        free_buckets_.push_back(id);
    }

private:
    void initialize_allocated(BucketId id) {
        BucketState<Generation>& state = table_[id];
        state.allocated = true;
        state.dirty = false;
        state.priority = kMaximumPriority;
        state.used_bytes = 0;
        state.dirty_bytes = 0;
        state.regions.clear();
        clean_heap_.push(id, state.priority);
    }

    BucketTable<Generation> table_;
    PriorityMinHeap clean_heap_;
    std::vector<BucketId> free_buckets_;
};

} // namespace bcache
