#pragma once

#include <cstddef>
#include <cstdint>
#include <map>

#include "hexalloc/avl_tree.h"
#include "hexalloc/bitmap_allocator.h"
#include "hexalloc/types.h"

namespace hexalloc {

struct AllocatorConfig {
  uint64_t capacity = 0;             // total device bytes
  uint64_t min_alloc_size = 4096;    // power-of-two allocation quantum
  std::size_t max_avl_extents = 1024;  // overflow threshold for the AVL pool
  std::size_t low_watermark = 0;     // migrate-back threshold; 0 => 3/4 of max
};

// Hybrid extent allocator for raw block devices (BlueStore-style).
//
// Free space lives in one of two places:
//  - the AVL pool: an offset-ordered coalescing map plus a size-bucketed AVL
//    tree (dual index), used on the fast path;
//  - a sparse bitmap fallback that absorbs small fragments once the AVL pool
//    grows past max_avl_extents, bounding per-extent metadata memory.
//
// Releases are two-phase: deferred_free() only stages extents in a pending
// set that is invisible to allocation; commit() merges them into the free
// pool once the caller's metadata is durable, rollback() drops the staged
// set (extents stay allocated). Not thread-safe; callers serialize access.
class HybridAllocator {
 public:
  explicit HybridAllocator(const AllocatorConfig& config);
  HybridAllocator(const HybridAllocator&) = delete;
  HybridAllocator& operator=(const HybridAllocator&) = delete;

  // Allocates `size` bytes (rounded up to min_alloc_size). On success returns
  // true and fills `out` with aligned, non-overlapping extents whose lengths
  // sum to the rounded size. Returns false (out cleared, state unchanged)
  // when the free pool cannot satisfy the request.
  bool allocate(uint64_t size, ExtentVector& out);

  // Immediately returns an aligned extent to the free pool, coalescing with
  // AVL-resident neighbours.
  void free(uint64_t offset, uint64_t length);

  // Stages an aligned extent for release without exposing it to allocation.
  void deferred_free(uint64_t offset, uint64_t length);
  // Merges all staged releases into the free pool; returns the new commit
  // fence sequence number.
  uint64_t commit();
  // Drops all staged releases; the extents remain allocated.
  void rollback();

  uint64_t capacity() const { return capacity_; }
  uint64_t min_alloc_size() const { return min_alloc_size_; }
  uint64_t free_bytes() const { return free_bytes_; }
  std::size_t avl_extent_count() const { return by_size_.size(); }
  uint64_t bitmap_free_bytes() const {
    return bitmap_.free_units() * min_alloc_size_;
  }
  std::size_t pending_extent_count() const { return pending_.size(); }
  uint64_t commit_sequence() const { return commit_seq_; }

 private:
  void release_to_pool(uint64_t offset, uint64_t length);
  void insert_free(uint64_t offset, uint64_t length);
  void take_from_avl(uint64_t offset, uint64_t take);
  void evict_to_bitmap();
  void reclaim_from_bitmap();
  void check_aligned(uint64_t offset, uint64_t length) const;

  uint64_t capacity_ = 0;
  uint64_t min_alloc_size_ = 0;
  std::size_t max_avl_extents_ = 0;
  std::size_t low_watermark_ = 0;

  std::map<uint64_t, uint64_t> by_offset_;  // offset -> length (AVL pool)
  ExtentSizeTree by_size_;                  // (length, offset) index
  BitmapAllocator bitmap_;                  // fragmentation fallback
  std::map<uint64_t, uint64_t> pending_;    // staged deferred releases
  uint64_t free_bytes_ = 0;                 // AVL pool + bitmap fallback
  uint64_t commit_seq_ = 0;
};

}  // namespace hexalloc
