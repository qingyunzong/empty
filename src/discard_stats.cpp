#include "titan/discard_stats.h"

#include <algorithm>

namespace titan {

void DiscardTracker::RegisterFile(uint64_t file_number, uint64_t file_size) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = files_.find(file_number);
  if (it == files_.end()) {
    FileGcInfo info;
    info.file_number = file_number;
    info.file_size = file_size;
    files_.emplace(file_number, info);
  } else {
    it->second.file_size = std::max(it->second.file_size, file_size);
  }
}

void DiscardTracker::AddDiscard(uint64_t file_number,
                                uint64_t discard_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = files_.find(file_number);
  if (it == files_.end()) {
    // The file may already have been GC'd and removed; its accounting is no
    // longer relevant.
    return;
  }
  FileGcInfo& info = it->second;
  // Discards may be reported while the file is still active (registered with
  // size 0); the sealed size arrives via RegisterFile later. Each obsolete
  // index is reported exactly once and points at a distinct record, so the
  // accumulated total cannot exceed the final file size.
  info.discardable_size += discard_bytes;
}

void DiscardTracker::RemoveFile(uint64_t file_number) {
  std::lock_guard<std::mutex> lock(mutex_);
  files_.erase(file_number);
}

std::vector<FileGcInfo> DiscardTracker::Snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<FileGcInfo> result;
  result.reserve(files_.size());
  for (const auto& entry : files_) {
    result.push_back(entry.second);
  }
  return result;
}

bool DiscardTracker::Get(uint64_t file_number, FileGcInfo* out) const {
  if (out == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = files_.find(file_number);
  if (it == files_.end()) {
    return false;
  }
  *out = it->second;
  return true;
}

uint64_t DiscardTracker::TotalDiscardableBytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  uint64_t total = 0;
  for (const auto& entry : files_) {
    total += entry.second.discardable_size;
  }
  return total;
}

std::size_t DiscardTracker::TrackedFileCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return files_.size();
}

}  // namespace titan
