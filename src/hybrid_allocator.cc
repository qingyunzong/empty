#include "hexalloc/hybrid_allocator.h"

#include <stdexcept>
#include <utility>

namespace hexalloc {

namespace {

bool is_power_of_two(uint64_t value) {
  return value != 0 && (value & (value - 1)) == 0;
}

}  // namespace

HybridAllocator::HybridAllocator(const AllocatorConfig& config)
    : bitmap_(config.min_alloc_size) {
  if (!is_power_of_two(config.min_alloc_size)) {
    throw std::invalid_argument("min_alloc_size must be a power of two");
  }
  if (config.capacity < config.min_alloc_size) {
    throw std::invalid_argument("capacity smaller than min_alloc_size");
  }
  if (config.max_avl_extents == 0) {
    throw std::invalid_argument("max_avl_extents must be positive");
  }
  min_alloc_size_ = config.min_alloc_size;
  capacity_ = config.capacity - config.capacity % min_alloc_size_;
  max_avl_extents_ = config.max_avl_extents;
  low_watermark_ = config.low_watermark != 0
                       ? config.low_watermark
                       : (config.max_avl_extents * 3) / 4;
  if (low_watermark_ > max_avl_extents_) {
    low_watermark_ = max_avl_extents_;
  }
  release_to_pool(0, capacity_);
}

void HybridAllocator::check_aligned(uint64_t offset, uint64_t length) const {
  if (length == 0 || offset % min_alloc_size_ != 0 ||
      length % min_alloc_size_ != 0) {
    throw std::invalid_argument("extent not aligned to min_alloc_size");
  }
}

void HybridAllocator::release_to_pool(uint64_t offset, uint64_t length) {
  insert_free(offset, length);
  free_bytes_ += length;
}

void HybridAllocator::insert_free(uint64_t offset, uint64_t length) {
  auto next = by_offset_.lower_bound(offset);
  if (next != by_offset_.end() && next->first == offset + length) {
    by_size_.erase(next->second, next->first);
    length += next->second;
    by_offset_.erase(next);
  }
  auto it = by_offset_.lower_bound(offset);
  if (it != by_offset_.begin()) {
    auto prev = std::prev(it);
    if (prev->first + prev->second == offset) {
      by_size_.erase(prev->second, prev->first);
      offset = prev->first;
      length += prev->second;
      by_offset_.erase(prev);
    }
  }
  by_offset_.emplace(offset, length);
  by_size_.insert(length, offset);
  evict_to_bitmap();
}

void HybridAllocator::take_from_avl(uint64_t offset, uint64_t take) {
  auto it = by_offset_.find(offset);
  const uint64_t length = it->second;
  by_size_.erase(length, offset);
  if (take < length) {
    by_offset_.emplace(offset + take, length - take);
    by_size_.insert(length - take, offset + take);
  }
  by_offset_.erase(it);
  free_bytes_ -= take;
}

void HybridAllocator::evict_to_bitmap() {
  while (by_size_.size() > max_avl_extents_) {
    uint64_t length = 0;
    uint64_t offset = 0;
    by_size_.get_smallest(length, offset);
    by_size_.erase(length, offset);
    by_offset_.erase(offset);
    bitmap_.mark_free(offset, length);
  }
}

void HybridAllocator::reclaim_from_bitmap() {
  while (by_size_.size() < low_watermark_) {
    uint64_t offset = 0;
    uint64_t length = 0;
    if (!bitmap_.pop_free_run(offset, length)) {
      break;
    }
    insert_free(offset, length);
  }
}

bool HybridAllocator::allocate(uint64_t size, ExtentVector& out) {
  out.clear();
  const uint64_t want =
      (size + min_alloc_size_ - 1) & ~(min_alloc_size_ - 1);
  if (want == 0) {
    return true;
  }
  if (want > free_bytes_) {
    return false;
  }
  // Fast path: best-fit single extent from the size-bucketed AVL tree.
  uint64_t length = 0;
  uint64_t offset = 0;
  if (by_size_.find_best_fit(want, length, offset)) {
    take_from_avl(offset, want);
    out.push_back({offset, want});
    return true;
  }
  // Slow path: assemble across AVL extents, largest first.
  uint64_t remaining = want;
  while (remaining > 0 && !by_size_.empty()) {
    by_size_.get_largest(length, offset);
    const uint64_t take = length < remaining ? length : remaining;
    take_from_avl(offset, take);
    out.push_back({offset, take});
    remaining -= take;
  }
  // Top up from the bitmap fallback bucket.
  if (remaining > 0) {
    ExtentVector extra = bitmap_.allocate(remaining / min_alloc_size_);
    uint64_t gained = 0;
    for (const Extent& extent : extra) {
      out.push_back(extent);
      gained += extent.length;
      remaining -= extent.length;
    }
    free_bytes_ -= gained;
  }
  if (remaining > 0) {
    // Defensive: cannot happen when want <= free_bytes_, but never leak.
    for (const Extent& extent : out) {
      release_to_pool(extent.offset, extent.length);
    }
    out.clear();
    return false;
  }
  return true;
}

void HybridAllocator::free(uint64_t offset, uint64_t length) {
  check_aligned(offset, length);
  release_to_pool(offset, length);
  reclaim_from_bitmap();
}

void HybridAllocator::deferred_free(uint64_t offset, uint64_t length) {
  check_aligned(offset, length);
  auto next = pending_.lower_bound(offset);
  if (next != pending_.end() && next->first == offset + length) {
    length += next->second;
    pending_.erase(next);
  }
  auto it = pending_.lower_bound(offset);
  if (it != pending_.begin()) {
    auto prev = std::prev(it);
    if (prev->first + prev->second == offset) {
      offset = prev->first;
      length += prev->second;
      pending_.erase(prev);
    }
  }
  pending_.emplace(offset, length);
}

uint64_t HybridAllocator::commit() {
  for (const auto& entry : pending_) {
    release_to_pool(entry.first, entry.second);
  }
  pending_.clear();
  reclaim_from_bitmap();
  return ++commit_seq_;
}

void HybridAllocator::rollback() { pending_.clear(); }

}  // namespace hexalloc
