#pragma once

#include <cstdint>
#include <unordered_set>
#include <vector>

#include "titan/discard_stats.h"

namespace titan {

struct GcBatchOptions {
  // Only files whose discardable_ratio is at least this value are eligible.
  double min_discard_ratio = 0.5;

  // Target minimum total byte size of a merged batch. The selector accumulates
  // highest-priority files until the batch reaches this size (or the candidates
  // are exhausted). Use 0 to disable the target.
  uint64_t min_gc_batch_size = 64ULL * 1024 * 1024;

  // Hard cap on the total byte size of one batch. A single eligible file
  // larger than the cap is still selected alone so that oversized files can
  // eventually be reclaimed.
  uint64_t max_gc_batch_size = 1024ULL * 1024 * 1024;
};

// Pure, deterministic batch chooser. Inputs are the latest per-file GC stats
// and the union of file numbers pinned by active read snapshots. Returns file
// numbers in processing priority order (highest discard ratio first).
class GcSelector {
 public:
  static std::vector<uint64_t> Select(
      const std::vector<FileGcInfo>& files,
      const std::unordered_set<uint64_t>& pinned_files,
      const GcBatchOptions& options);

  static std::vector<uint64_t> Select(const std::vector<FileGcInfo>& files,
                                      const GcBatchOptions& options) {
    const std::unordered_set<uint64_t> no_pins;
    return Select(files, no_pins, options);
  }
};

}  // namespace titan
