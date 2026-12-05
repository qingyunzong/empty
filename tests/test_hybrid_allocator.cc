#include <cstdint>
#include <iostream>
#include <iterator>
#include <map>
#include <random>
#include <string>

#include "hexalloc/hybrid_allocator.h"

namespace {

using hexalloc::AllocatorConfig;
using hexalloc::Extent;
using hexalloc::ExtentVector;
using hexalloc::HybridAllocator;

int g_failures = 0;

void check(bool cond, const char* expr, const char* file, int line) {
  if (!cond) {
    std::cerr << file << ':' << line << ": CHECK failed: " << expr << '\n';
    ++g_failures;
  }
}

#define CHECK(cond) check((cond), #cond, __FILE__, __LINE__)

constexpr uint64_t kUnit = 4096;

uint64_t sum_lengths(const ExtentVector& extents) {
  uint64_t total = 0;
  for (const Extent& extent : extents) {
    total += extent.length;
  }
  return total;
}

bool all_aligned(const ExtentVector& extents, uint64_t alignment) {
  for (const Extent& extent : extents) {
    if (extent.offset % alignment != 0 || extent.length % alignment != 0) {
      return false;
    }
  }
  return true;
}

bool contains_offset(const ExtentVector& extents, uint64_t offset) {
  for (const Extent& extent : extents) {
    if (extent.offset == offset) {
      return true;
    }
  }
  return false;
}

void test_basic_alloc_free_coalesce() {
  AllocatorConfig config;
  config.capacity = 1024 * kUnit;
  config.min_alloc_size = kUnit;
  HybridAllocator alloc(config);

  ExtentVector out;
  CHECK(alloc.allocate(kUnit, out));
  CHECK(out.size() == 1 && out[0].offset == 0 && out[0].length == kUnit);
  CHECK(alloc.allocate(kUnit, out));
  CHECK(out.size() == 1 && out[0].offset == kUnit);

  alloc.free(0, kUnit);
  CHECK(alloc.avl_extent_count() == 2);
  alloc.free(kUnit, kUnit);
  CHECK(alloc.avl_extent_count() == 1);
  CHECK(alloc.free_bytes() == alloc.capacity());
}

void test_alignment_rounding() {
  AllocatorConfig config;
  config.capacity = 256 * kUnit;
  config.min_alloc_size = kUnit;
  HybridAllocator alloc(config);

  ExtentVector out;
  CHECK(alloc.allocate(1000, out));
  CHECK(sum_lengths(out) == kUnit);
  CHECK(alloc.allocate(5000, out));
  CHECK(sum_lengths(out) == 2 * kUnit);
  CHECK(all_aligned(out, kUnit));
}

void test_best_fit() {
  AllocatorConfig config;
  config.capacity = 256 * kUnit;
  config.min_alloc_size = kUnit;
  HybridAllocator alloc(config);

  ExtentVector out;
  CHECK(alloc.allocate(kUnit, out));      // a   @ 0
  CHECK(alloc.allocate(kUnit, out));      // x1  @ 4K
  CHECK(alloc.allocate(4 * kUnit, out));  // b   @ 8K
  CHECK(alloc.allocate(kUnit, out));      // x2  @ 24K
  CHECK(alloc.allocate(2 * kUnit, out));  // c   @ 28K
  CHECK(alloc.allocate(kUnit, out));      // x3  @ 36K

  alloc.free(0, kUnit);
  alloc.free(2 * kUnit, 4 * kUnit);
  alloc.free(7 * kUnit, 2 * kUnit);
  CHECK(alloc.avl_extent_count() == 4);

  CHECK(alloc.allocate(kUnit, out));
  CHECK(out.size() == 1 && out[0].offset == 0);  // exact 4K hole
  CHECK(alloc.allocate(2 * kUnit, out));
  CHECK(out.size() == 1 && out[0].offset == 7 * kUnit);  // exact 8K hole
  CHECK(alloc.allocate(4 * kUnit, out));
  CHECK(out.size() == 1 && out[0].offset == 2 * kUnit);  // exact 16K hole
}

void test_large_disk_64bit_offsets() {
  AllocatorConfig config;
  config.capacity = uint64_t{1} << 50;  // 1 PiB sparse device
  config.min_alloc_size = kUnit;
  config.max_avl_extents = 2;
  config.low_watermark = 1;
  HybridAllocator alloc(config);

  ExtentVector out;
  CHECK(alloc.allocate(config.capacity - 3 * kUnit, out));
  CHECK(out.size() == 1 && out[0].offset == 0);

  const uint64_t high1 = config.capacity - (uint64_t{1} << 20);
  const uint64_t high2 = config.capacity - (uint64_t{2} << 20);
  alloc.free(high1, kUnit);
  CHECK(alloc.avl_extent_count() == 2);
  alloc.free(high2, kUnit);
  // Overflow: smallest fragment spills into the bitmap fallback.
  CHECK(alloc.avl_extent_count() == 2);
  CHECK(alloc.bitmap_free_bytes() == kUnit);

  // 20K request: 12K + 4K from the AVL pool, 4K topped up from the bitmap
  // at a >2^32 offset.
  CHECK(alloc.allocate(5 * kUnit, out));
  CHECK(sum_lengths(out) == 5 * kUnit);
  CHECK(contains_offset(out, high2));
  CHECK(all_aligned(out, kUnit));
  CHECK(alloc.bitmap_free_bytes() == 0);

  // Allocation above 2^32 from the AVL pool.
  alloc.free(high1, kUnit);
  CHECK(alloc.allocate(kUnit, out));
  CHECK(out.size() == 1 && out[0].offset == high1);
  CHECK(out[0].offset > (uint64_t{1} << 32));
}

void test_fragmentation_fallback_and_reclaim() {
  AllocatorConfig config;
  config.capacity = 4096 * kUnit;  // 16 MiB
  config.min_alloc_size = kUnit;
  config.max_avl_extents = 16;
  config.low_watermark = 12;
  HybridAllocator alloc(config);

  constexpr uint64_t kBlocks = 64;
  for (uint64_t i = 0; i < kBlocks; ++i) {
    ExtentVector out;
    CHECK(alloc.allocate(kUnit, out));
    CHECK(out.size() == 1 && out[0].offset == i * kUnit);
  }
  // Interleaved frees: 32 isolated 4K fragments overflow the AVL pool.
  for (uint64_t i = 1; i < kBlocks; i += 2) {
    alloc.free(i * kUnit, kUnit);
  }
  CHECK(alloc.avl_extent_count() == 16);
  CHECK(alloc.bitmap_free_bytes() == 16 * kUnit);
  CHECK(alloc.free_bytes() == config.capacity - (kBlocks / 2) * kUnit);

  // Freeing the rest coalesces everything; the pool drops below the low
  // watermark and bitmap fragments migrate back smoothly.
  for (uint64_t i = 0; i < kBlocks; i += 2) {
    alloc.free(i * kUnit, kUnit);
  }
  CHECK(alloc.free_bytes() == config.capacity);
  CHECK(alloc.bitmap_free_bytes() == 0);
  CHECK(alloc.avl_extent_count() == 1);
}

void test_cross_fragment_assembly() {
  AllocatorConfig config;
  config.capacity = 64 * kUnit;
  config.min_alloc_size = kUnit;
  config.max_avl_extents = 2;
  config.low_watermark = 1;
  HybridAllocator alloc(config);

  // Consume the whole device in 4K units.
  for (uint64_t i = 0; i < 64; ++i) {
    ExtentVector out;
    CHECK(alloc.allocate(kUnit, out));
  }
  // Four isolated 4K holes; two overflow into the bitmap bucket.
  alloc.free(1 * kUnit, kUnit);
  alloc.free(5 * kUnit, kUnit);
  alloc.free(9 * kUnit, kUnit);
  alloc.free(13 * kUnit, kUnit);
  CHECK(alloc.avl_extent_count() == 2);
  CHECK(alloc.bitmap_free_bytes() == 2 * kUnit);

  // 16K cannot fit any single extent: assembled across both AVL fragments
  // and both bitmap fragments.
  ExtentVector out;
  CHECK(alloc.allocate(4 * kUnit, out));
  CHECK(out.size() == 4);
  CHECK(sum_lengths(out) == 4 * kUnit);
  CHECK(contains_offset(out, 1 * kUnit));
  CHECK(contains_offset(out, 5 * kUnit));
  CHECK(contains_offset(out, 9 * kUnit));
  CHECK(contains_offset(out, 13 * kUnit));
  CHECK(alloc.free_bytes() == 0);
}

void test_deferred_release_and_rollback() {
  AllocatorConfig config;
  config.capacity = 64 * kUnit;
  config.min_alloc_size = kUnit;
  HybridAllocator alloc(config);

  ExtentVector out;
  CHECK(alloc.allocate(16 * kUnit, out));  // A @ 0
  CHECK(out[0].offset == 0);

  alloc.deferred_free(0, 16 * kUnit);
  CHECK(alloc.pending_extent_count() == 1);
  CHECK(alloc.free_bytes() == config.capacity - 16 * kUnit);

  // Not visible before commit: the next allocation must skip the staged
  // region and land at 64K.
  CHECK(alloc.allocate(16 * kUnit, out));  // C @ 64K
  CHECK(out.size() == 1 && out[0].offset == 16 * kUnit);

  // Rollback keeps the extent allocated.
  alloc.deferred_free(16 * kUnit, 16 * kUnit);
  alloc.rollback();
  CHECK(alloc.pending_extent_count() == 0);
  CHECK(alloc.allocate(16 * kUnit, out));  // D @ 128K
  CHECK(out.size() == 1 && out[0].offset == 32 * kUnit);

  // Commit publishes staged releases; the space becomes reusable.
  alloc.deferred_free(16 * kUnit, 16 * kUnit);
  const uint64_t seq = alloc.commit();
  CHECK(seq == 1);
  CHECK(alloc.pending_extent_count() == 0);
  CHECK(alloc.allocate(16 * kUnit, out));  // E reuses 64K
  CHECK(out.size() == 1 && out[0].offset == 16 * kUnit);

  alloc.deferred_free(0, 16 * kUnit);
  alloc.commit();
  CHECK(alloc.allocate(16 * kUnit, out));  // finally reuses 0
  CHECK(out.size() == 1 && out[0].offset == 0);
}

void test_enospc_keeps_state() {
  AllocatorConfig config;
  config.capacity = 32 * kUnit;
  config.min_alloc_size = kUnit;
  HybridAllocator alloc(config);

  ExtentVector out;
  CHECK(alloc.allocate(25 * kUnit, out));
  const uint64_t free_before = alloc.free_bytes();
  CHECK(!alloc.allocate(200 * kUnit, out));
  CHECK(out.empty());
  CHECK(alloc.free_bytes() == free_before);
  CHECK(alloc.avl_extent_count() == 1);
}

void test_fuzz_against_model() {
  AllocatorConfig config;
  config.capacity = 2048 * kUnit;  // 8 MiB
  config.min_alloc_size = kUnit;
  config.max_avl_extents = 64;
  config.low_watermark = 48;
  HybridAllocator alloc(config);

  std::mt19937_64 rng(20261206);
  std::map<uint64_t, uint64_t> live;        // allocated, owned by caller
  std::map<uint64_t, uint64_t> quarantine;  // staged, not yet committed
  uint64_t live_bytes = 0;
  uint64_t quarantine_bytes = 0;

  auto collides = [](const std::map<uint64_t, uint64_t>& regions,
                     uint64_t offset, uint64_t length) {
    auto it = regions.lower_bound(offset);
    if (it != regions.end() && it->first < offset + length) {
      return true;
    }
    if (it != regions.begin()) {
      auto prev = std::prev(it);
      if (prev->first + prev->second > offset) {
        return true;
      }
    }
    return false;
  };

  for (uint64_t step = 0; step < 4000; ++step) {
    const uint64_t dice = rng() % 100;
    if (dice < 45) {
      const uint64_t want = (1 + rng() % 64) * kUnit;
      ExtentVector out;
      if (alloc.allocate(want, out)) {
        CHECK(sum_lengths(out) == want);
        CHECK(all_aligned(out, kUnit));
        for (const Extent& extent : out) {
          CHECK(!collides(live, extent.offset, extent.length));
          CHECK(!collides(quarantine, extent.offset, extent.length));
          live.emplace(extent.offset, extent.length);
          live_bytes += extent.length;
        }
      }
    } else if (dice < 80 && !live.empty()) {
      auto it = std::next(live.begin(),
                          static_cast<std::ptrdiff_t>(rng() % live.size()));
      const uint64_t offset = it->first;
      const uint64_t length = it->second;
      live.erase(it);
      live_bytes -= length;
      if (rng() % 2 == 0) {
        alloc.free(offset, length);
      } else {
        alloc.deferred_free(offset, length);
        quarantine.emplace(offset, length);
        quarantine_bytes += length;
      }
    } else if (dice < 90) {
      alloc.commit();
      quarantine.clear();
      quarantine_bytes = 0;
    } else {
      alloc.rollback();
      for (const auto& entry : quarantine) {
        live.emplace(entry.first, entry.second);
        live_bytes += entry.second;
      }
      quarantine.clear();
      quarantine_bytes = 0;
    }
    CHECK(alloc.free_bytes() ==
          config.capacity - live_bytes - quarantine_bytes);
  }

  alloc.commit();
  quarantine.clear();
  for (const auto& entry : live) {
    alloc.free(entry.first, entry.second);
  }
  CHECK(alloc.free_bytes() == config.capacity);
  CHECK(alloc.bitmap_free_bytes() == 0);
  CHECK(alloc.avl_extent_count() == 1);
}

struct TestCase {
  const char* name;
  void (*fn)();
};

}  // namespace

int main() {
  const TestCase tests[] = {
      {"basic_alloc_free_coalesce", test_basic_alloc_free_coalesce},
      {"alignment_rounding", test_alignment_rounding},
      {"best_fit", test_best_fit},
      {"large_disk_64bit_offsets", test_large_disk_64bit_offsets},
      {"fragmentation_fallback_and_reclaim",
       test_fragmentation_fallback_and_reclaim},
      {"cross_fragment_assembly", test_cross_fragment_assembly},
      {"deferred_release_and_rollback", test_deferred_release_and_rollback},
      {"enospc_keeps_state", test_enospc_keeps_state},
      {"fuzz_against_model", test_fuzz_against_model},
  };
  for (const TestCase& test : tests) {
    const int before = g_failures;
    test.fn();
    std::cout << (g_failures == before ? "PASS " : "FAIL ") << test.name
              << '\n';
  }
  if (g_failures != 0) {
    std::cerr << g_failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "all tests passed\n";
  return 0;
}
