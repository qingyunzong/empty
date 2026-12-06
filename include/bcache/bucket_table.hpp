#pragma once

#include "bcache/types.hpp"

#include <algorithm>
#include <limits>
#include <type_traits>
#include <vector>

namespace bcache {

struct CacheRegion {
    Lba lba = 0;
    uint64_t length_bytes = 0;
    uint32_t bucket_offset = 0;
    bool dirty = false;
};

template <typename Generation>
struct BucketState {
    BucketId id = 0;
    Generation generation = 0;
    uint16_t priority = 0;
    bool allocated = false;
    bool dirty = false;
    bool wrap_gc_done = false;
    uint64_t used_bytes = 0;
    uint64_t dirty_bytes = 0;
    std::vector<CacheRegion> regions;
};

template <typename Generation>
class BucketTable {
    static_assert(std::is_unsigned<Generation>::value, "Generation must be unsigned");

public:
    explicit BucketTable(uint32_t bucket_count, Generation wrap_margin = static_cast<Generation>(8))
        : buckets_(bucket_count), wrap_margin_(wrap_margin) {
        for (uint32_t id = 0; id < bucket_count; ++id) {
            buckets_[id].id = id;
        }
    }

    uint32_t count() const noexcept {
        return static_cast<uint32_t>(buckets_.size());
    }

    bool valid(BucketId id) const noexcept {
        return id < buckets_.size();
    }

    BucketState<Generation>& operator[](BucketId id) {
        if (!valid(id)) {
            throw BcacheError("bucket index out of range");
        }
        return buckets_[id];
    }

    const BucketState<Generation>& operator[](BucketId id) const {
        if (!valid(id)) {
            throw BcacheError("bucket index out of range");
        }
        return buckets_[id];
    }

    Generation generation(BucketId id) const {
        return (*this)[id].generation;
    }

    bool matches(BucketId id, Generation expected_generation) const noexcept {
        return valid(id) && buckets_[id].generation == expected_generation;
    }

    Generation advance_generation(BucketId id) {
        BucketState<Generation>& state = (*this)[id];
        const uint64_t next = static_cast<uint64_t>(state.generation) + 1ULL;
        state.generation = static_cast<Generation>(next);
        if (state.generation == static_cast<Generation>(0)) {
            state.wrap_gc_done = false;
        }
        return state.generation;
    }

    bool wrap_gc_due(Generation current_generation) const noexcept {
        const uint64_t maximum = static_cast<uint64_t>(std::numeric_limits<Generation>::max());
        const uint64_t current = static_cast<uint64_t>(current_generation);
        const uint64_t margin = static_cast<uint64_t>(wrap_margin_);
        return maximum - current <= margin;
    }

    bool wrap_gc_done(BucketId id) const {
        return (*this)[id].wrap_gc_done;
    }

    void set_wrap_gc_done(BucketId id, bool value) {
        (*this)[id].wrap_gc_done = value;
    }

    void set_generation_for_test(BucketId id, Generation generation) {
        (*this)[id].generation = generation;
        (*this)[id].wrap_gc_done = false;
    }

    void decay_priority(BucketId id, uint16_t step) {
        BucketState<Generation>& state = (*this)[id];
        state.priority = state.priority > step ? static_cast<uint16_t>(state.priority - step) : 0;
    }

    void refresh_priority(BucketId id) {
        (*this)[id].priority = kMaximumPriority;
    }

    void reset_runtime(BucketId id) {
        BucketState<Generation>& state = (*this)[id];
        state.allocated = false;
        state.dirty = false;
        state.priority = 0;
        state.used_bytes = 0;
        state.dirty_bytes = 0;
        state.regions.clear();
    }

private:
    std::vector<BucketState<Generation>> buckets_;
    Generation wrap_margin_;
};

} // namespace bcache
