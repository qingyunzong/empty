#include "titan/gc_selector.h"

#include <algorithm>

namespace titan {
namespace {

struct Candidate {
  uint64_t file_number;
  uint64_t file_size;
  uint64_t discardable_size;
  double ratio;
};

}  // namespace

std::vector<uint64_t> GcSelector::Select(
    const std::vector<FileGcInfo>& files,
    const std::unordered_set<uint64_t>& pinned_files,
    const GcBatchOptions& options) {
  std::vector<Candidate> candidates;
  candidates.reserve(files.size());

  for (const FileGcInfo& info : files) {
    if (info.file_size == 0 || info.discardable_size == 0) {
      continue;
    }
    if (info.discardable_ratio() < options.min_discard_ratio) {
      continue;
    }
    if (pinned_files.find(info.file_number) != pinned_files.end()) {
      // An active read snapshot may still reference this expired file.
      continue;
    }
    candidates.push_back(Candidate{info.file_number, info.file_size,
                                   info.discardable_size,
                                   info.discardable_ratio()});
  }

  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& left, const Candidate& right) {
              if (left.ratio != right.ratio) {
                return left.ratio > right.ratio;
              }
              if (left.discardable_size != right.discardable_size) {
                return left.discardable_size > right.discardable_size;
              }
              return left.file_number < right.file_number;
            });

  std::vector<uint64_t> batch;
  uint64_t batch_bytes = 0;
  for (const Candidate& candidate : candidates) {
    const bool fits_cap =
        candidate.file_size <= options.max_gc_batch_size &&
        batch_bytes <=
            options.max_gc_batch_size - candidate.file_size;
    if (!batch.empty() && !fits_cap) {
      // Does not fit under the hard cap; a later smaller file may still fit.
      continue;
    }
    batch.push_back(candidate.file_number);
    batch_bytes += candidate.file_size;

    if (options.min_gc_batch_size > 0 &&
        batch_bytes >= options.min_gc_batch_size) {
      break;
    }
  }
  return batch;
}

}  // namespace titan
