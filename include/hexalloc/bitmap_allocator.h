#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>

#include "hexalloc/types.h"

namespace hexalloc {

// Fallback allocator used when the AVL extent pool overflows. Free space is
// tracked as a sparse btree (std::map) of fixed-size bitmap chunks keyed by
// chunk index, so 64-bit offset devices only pay memory for chunks that
// actually hold migrated fragments. One bit == one min_alloc_size unit.
class BitmapAllocator {
 public:
  explicit BitmapAllocator(uint64_t min_alloc_size);
  BitmapAllocator(const BitmapAllocator&) = delete;
  BitmapAllocator& operator=(const BitmapAllocator&) = delete;

  // Marks an aligned range as free (idempotent per bit).
  void mark_free(uint64_t offset, uint64_t length);
  // Allocates up to want_units units. May return less than requested,
  // assembled from multiple runs; extents are aligned and non-adjacent.
  ExtentVector allocate(uint64_t want_units);
  // Removes and returns one free run (used for migration back to the AVL
  // pool). Returns false when the bitmap holds no free units.
  bool pop_free_run(uint64_t& offset, uint64_t& length);

  uint64_t free_units() const { return free_units_; }
  bool empty() const { return free_units_ == 0; }
  std::size_t chunk_count() const { return chunks_.size(); }

 private:
  static constexpr uint64_t kBitsPerWord = 64;
  static constexpr uint64_t kWordsPerChunk = 64;
  static constexpr uint64_t kUnitsPerChunk = kBitsPerWord * kWordsPerChunk;

  struct Chunk {
    std::array<uint64_t, kWordsPerChunk> words{};  // bit set => unit free
    uint64_t free_count = 0;
  };

  static bool find_run(const Chunk& chunk, uint64_t from, uint64_t& start,
                       uint64_t& length);
  static void clear_range(Chunk& chunk, uint64_t start, uint64_t count);

  uint64_t min_alloc_size_;
  std::map<uint64_t, Chunk> chunks_;  // chunk index -> chunk
  uint64_t free_units_ = 0;
};

}  // namespace hexalloc
