#include <cstdint>
#include <unordered_set>
#include <vector>

#include "titan/gc_selector.h"
#include "test_framework.h"

using namespace titan;

namespace {

FileGcInfo MakeInfo(uint64_t number, uint64_t size, uint64_t discardable) {
  FileGcInfo info;
  info.file_number = number;
  info.file_size = size;
  info.discardable_size = discardable;
  return info;
}

}  // namespace

TEST(SelectorFiltersByRatioAndPinnedSnapshots) {
  std::vector<FileGcInfo> files = {
      MakeInfo(1, 1000, 900),  // ratio 0.9
      MakeInfo(2, 1000, 400),  // ratio 0.4 below default 0.5
      MakeInfo(3, 1000, 500),  // ratio 0.5 exactly
      MakeInfo(4, 1000, 0),    // no discard
  };
  GcBatchOptions options;
  options.min_gc_batch_size = 0;
  options.max_gc_batch_size = 100000;

  std::vector<uint64_t> chosen = GcSelector::Select(files, options);
  ASSERT_EQ(chosen.size(), 2U);
  ASSERT_EQ(chosen[0], 1U);  // highest ratio first
  ASSERT_EQ(chosen[1], 3U);  // ratio exactly at threshold included

  std::unordered_set<uint64_t> pinned{1};
  chosen = GcSelector::Select(files, pinned, options);
  ASSERT_EQ(chosen.size(), 1U);
  ASSERT_EQ(chosen[0], 3U);

  pinned.insert(3);
  chosen = GcSelector::Select(files, pinned, options);
  ASSERT_TRUE(chosen.empty());
}

TEST(SelectorRespectsMaxBatchCapAndPriorityOrder) {
  std::vector<FileGcInfo> files = {
      MakeInfo(1, 400, 400),   // ratio 1.0, size 400
      MakeInfo(2, 100, 90),    // ratio 0.9
      MakeInfo(3, 100, 80),    // ratio 0.8
      MakeInfo(4, 100, 70),    // ratio 0.7
      MakeInfo(5, 100, 60),    // ratio 0.6
  };
  GcBatchOptions options;
  options.min_discard_ratio = 0.5;
  options.min_gc_batch_size = 0;
  options.max_gc_batch_size = 500;

  std::vector<uint64_t> chosen = GcSelector::Select(files, options);
  // Priority order: 1 (ratio 1.0). Adding file 2 gives 500 == cap.
  // File 3 would make 600 > cap and is skipped; later smaller files also
  // cannot fit because the remaining capacity is zero.
  ASSERT_EQ(chosen.size(), 2U);
  ASSERT_EQ(chosen[0], 1U);
  ASSERT_EQ(chosen[1], 2U);
}

TEST(SelectorAdmitsOversizedFirstFile) {
  std::vector<FileGcInfo> files = {
      MakeInfo(10, 2000, 1800),  // larger than max cap
      MakeInfo(11, 100, 90),
  };
  GcBatchOptions options;
  options.min_discard_ratio = 0.5;
  options.min_gc_batch_size = 0;
  options.max_gc_batch_size = 500;

  std::vector<uint64_t> chosen = GcSelector::Select(files, options);
  ASSERT_EQ(chosen.size(), 1U);
  ASSERT_EQ(chosen[0], 10U);
}

TEST(SelectorAccumulatesToMinBatchTarget) {
  std::vector<FileGcInfo> files = {
      MakeInfo(1, 100, 95),  // 0.95
      MakeInfo(2, 100, 90),  // 0.90
      MakeInfo(3, 100, 85),  // 0.85
      MakeInfo(4, 100, 80),  // 0.80
  };
  GcBatchOptions options;
  options.min_discard_ratio = 0.5;
  options.min_gc_batch_size = 250;
  options.max_gc_batch_size = 10000;

  std::vector<uint64_t> chosen = GcSelector::Select(files, options);
  // 100 -> 200 -> 300 reaches the 250 target after three files.
  ASSERT_EQ(chosen.size(), 3U);
  ASSERT_EQ(chosen[0], 1U);
  ASSERT_EQ(chosen[1], 2U);
  ASSERT_EQ(chosen[2], 3U);
}

TEST(SelectorTieBreaksDeterministically) {
  std::vector<FileGcInfo> files = {
      MakeInfo(30, 1000, 500),
      MakeInfo(10, 1000, 500),
      MakeInfo(20, 1000, 500),
  };
  GcBatchOptions options;
  options.min_discard_ratio = 0.5;
  options.min_gc_batch_size = 0;
  options.max_gc_batch_size = 100000;

  std::vector<uint64_t> chosen = GcSelector::Select(files, options);
  ASSERT_EQ(chosen, (std::vector<uint64_t>{10U, 20U, 30U}));
}

TEST(SelectorEmptyInputs) {
  GcBatchOptions options;
  ASSERT_TRUE(GcSelector::Select({}, options).empty());
  std::unordered_set<uint64_t> pins{1};
  ASSERT_TRUE(GcSelector::Select({}, pins, options).empty());
}
