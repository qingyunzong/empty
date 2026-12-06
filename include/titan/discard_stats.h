#pragma once

#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "titan/blob_index.h"

namespace titan {

// Per-BlobFile GC accounting. `discardable_size` accumulates the encoded size
// of BlobIndexes whose LSM versions were invalidated by Compaction.
struct FileGcInfo {
  uint64_t file_number = 0;
  uint64_t file_size = 0;
  uint64_t discardable_size = 0;

  double discardable_ratio() const noexcept {
    if (file_size == 0) {
      return 0.0;
    }
    return static_cast<double>(discardable_size) /
           static_cast<double>(file_size);
  }
};

// Thread-safe accumulator populated by LSM Compaction callbacks.
class DiscardTracker {
 public:
  void RegisterFile(uint64_t file_number, uint64_t file_size);

  // Compaction callback entry point: a discarded LSM version referenced
  // `discard_bytes` inside `file_number`.
  void AddDiscard(uint64_t file_number, uint64_t discard_bytes);

  // Convenience overload used by the compaction pipeline.
  void OnCompactionDiscard(const BlobIndex& index) {
    AddDiscard(index.file_number, index.size);
  }

  void RemoveFile(uint64_t file_number);

  std::vector<FileGcInfo> Snapshot() const;
  bool Get(uint64_t file_number, FileGcInfo* out) const;
  uint64_t TotalDiscardableBytes() const;
  std::size_t TrackedFileCount() const;

 private:
  mutable std::mutex mutex_;
  std::unordered_map<uint64_t, FileGcInfo> files_;
};

// Callback interface implemented by the Compaction pipeline observers. When LSM
// Compaction drops an obsolete version that points into a BlobFile, the
// pipeline reports the BlobIndex through OnBlobIndexObsolete.
class CompactionCallback {
 public:
  virtual ~CompactionCallback() = default;
  virtual void OnBlobIndexObsolete(const BlobIndex& index) = 0;
};

// Bridges Compaction callbacks into a DiscardTracker.
class DiscardCompactionCallback : public CompactionCallback {
 public:
  explicit DiscardCompactionCallback(DiscardTracker* tracker)
      : tracker_(tracker) {}

  void OnBlobIndexObsolete(const BlobIndex& index) override {
    if (tracker_ != nullptr) {
      tracker_->OnCompactionDiscard(index);
    }
  }

 private:
  DiscardTracker* tracker_;
};

}  // namespace titan
