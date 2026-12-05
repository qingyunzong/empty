#include "hexalloc/bitmap_allocator.h"

namespace hexalloc {

BitmapAllocator::BitmapAllocator(uint64_t min_alloc_size)
    : min_alloc_size_(min_alloc_size) {}

bool BitmapAllocator::find_run(const Chunk& chunk, uint64_t from,
                               uint64_t& start, uint64_t& length) {
  uint64_t pos = from;
  while (pos < kUnitsPerChunk) {
    const uint64_t word_idx = pos / kBitsPerWord;
    const uint64_t bit_idx = pos % kBitsPerWord;
    const uint64_t masked = chunk.words[word_idx] & (~0ULL << bit_idx);
    if (masked == 0) {
      pos = (word_idx + 1) * kBitsPerWord;
      continue;
    }
    const uint64_t run_start =
        word_idx * kBitsPerWord +
        static_cast<uint64_t>(__builtin_ctzll(masked));
    uint64_t run_len = 0;
    uint64_t scan = run_start;
    while (scan < kUnitsPerChunk) {
      const uint64_t wi = scan / kBitsPerWord;
      const uint64_t bi = scan % kBitsPerWord;
      const uint64_t word = chunk.words[wi] >> bi;
      const uint64_t inverted = ~word;
      const uint64_t run = inverted == 0
                               ? kBitsPerWord - bi
                               : static_cast<uint64_t>(__builtin_ctzll(inverted));
      run_len += run;
      scan += run;
      if (run < kBitsPerWord - bi) {
        break;
      }
    }
    start = run_start;
    length = run_len;
    return true;
  }
  return false;
}

void BitmapAllocator::clear_range(Chunk& chunk, uint64_t start,
                                  uint64_t count) {
  uint64_t pos = start;
  uint64_t left = count;
  while (left > 0) {
    const uint64_t word_idx = pos / kBitsPerWord;
    const uint64_t bit_idx = pos % kBitsPerWord;
    const uint64_t n =
        left < kBitsPerWord - bit_idx ? left : kBitsPerWord - bit_idx;
    const uint64_t mask =
        (n == kBitsPerWord ? ~0ULL : ((1ULL << n) - 1ULL)) << bit_idx;
    chunk.words[word_idx] &= ~mask;
    chunk.free_count -= n;
    pos += n;
    left -= n;
  }
}

void BitmapAllocator::mark_free(uint64_t offset, uint64_t length) {
  const uint64_t first_unit = offset / min_alloc_size_;
  const uint64_t count = length / min_alloc_size_;
  for (uint64_t i = 0; i < count; ++i) {
    const uint64_t unit = first_unit + i;
    const uint64_t chunk_idx = unit / kUnitsPerChunk;
    const uint64_t bit = unit % kUnitsPerChunk;
    Chunk& chunk = chunks_[chunk_idx];
    const uint64_t mask = 1ULL << (bit % kBitsPerWord);
    uint64_t& word = chunk.words[bit / kBitsPerWord];
    if ((word & mask) == 0) {
      word |= mask;
      ++chunk.free_count;
      ++free_units_;
    }
  }
}

ExtentVector BitmapAllocator::allocate(uint64_t want_units) {
  ExtentVector out;
  if (want_units == 0) {
    return out;
  }
  uint64_t remaining = want_units;
  // Pass 1: first-fit single run that satisfies the whole request.
  for (auto it = chunks_.begin(); it != chunks_.end(); ++it) {
    Chunk& chunk = it->second;
    if (chunk.free_count < remaining) {
      continue;
    }
    uint64_t from = 0;
    uint64_t start = 0;
    uint64_t len = 0;
    while (find_run(chunk, from, start, len)) {
      if (len >= remaining) {
        clear_range(chunk, start, remaining);
        free_units_ -= remaining;
        out.push_back({(it->first * kUnitsPerChunk + start) * min_alloc_size_,
                       remaining * min_alloc_size_});
        if (chunk.free_count == 0) {
          chunks_.erase(it);
        }
        return out;
      }
      from = start + len;
    }
  }
  // Pass 2: greedy assembly from the largest run of each chunk, revisiting
  // chunks that still hold free units.
  while (remaining > 0) {
    bool progress = false;
    for (auto it = chunks_.begin(); it != chunks_.end() && remaining > 0;) {
      Chunk& chunk = it->second;
      if (chunk.free_count == 0) {
        ++it;
        continue;
      }
      uint64_t from = 0;
      uint64_t start = 0;
      uint64_t len = 0;
      uint64_t best_start = 0;
      uint64_t best_len = 0;
      while (find_run(chunk, from, start, len)) {
        if (len > best_len) {
          best_len = len;
          best_start = start;
        }
        from = start + len;
      }
      const uint64_t take = best_len < remaining ? best_len : remaining;
      clear_range(chunk, best_start, take);
      free_units_ -= take;
      remaining -= take;
      out.push_back(
          {(it->first * kUnitsPerChunk + best_start) * min_alloc_size_,
           take * min_alloc_size_});
      progress = true;
      if (chunk.free_count == 0) {
        it = chunks_.erase(it);
      } else {
        ++it;
      }
    }
    if (!progress) {
      break;
    }
  }
  return out;
}

bool BitmapAllocator::pop_free_run(uint64_t& offset, uint64_t& length) {
  for (auto it = chunks_.begin(); it != chunks_.end(); ++it) {
    Chunk& chunk = it->second;
    if (chunk.free_count == 0) {
      continue;
    }
    uint64_t start = 0;
    uint64_t len = 0;
    if (!find_run(chunk, 0, start, len)) {
      continue;
    }
    clear_range(chunk, start, len);
    free_units_ -= len;
    offset = (it->first * kUnitsPerChunk + start) * min_alloc_size_;
    length = len * min_alloc_size_;
    if (chunk.free_count == 0) {
      chunks_.erase(it);
    }
    return true;
  }
  return false;
}

}  // namespace hexalloc
