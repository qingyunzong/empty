#include "titan/snapshot.h"

#include <utility>

namespace titan {

uint64_t SnapshotManager::Acquire(
    const std::function<std::vector<uint64_t>()>& list_files) {
  std::lock_guard<std::mutex> lock(mutex_);
  const uint64_t id = next_snapshot_id_++;
  std::unordered_set<uint64_t> pinned;
  if (list_files) {
    std::vector<uint64_t> files = list_files();
    pinned.reserve(files.size());
    for (uint64_t file_number : files) {
      pinned.insert(file_number);
    }
  }
  snapshots_.emplace(id, std::move(pinned));
  return id;
}

void SnapshotManager::Release(uint64_t snapshot_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  snapshots_.erase(snapshot_id);
}

bool SnapshotManager::IsPinnedLocked(uint64_t file_number) const {
  for (const auto& entry : snapshots_) {
    if (entry.second.find(file_number) != entry.second.end()) {
      return true;
    }
  }
  return false;
}

bool SnapshotManager::IsFilePinned(uint64_t file_number) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return IsPinnedLocked(file_number);
}

std::unordered_set<uint64_t> SnapshotManager::PinnedFiles() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::unordered_set<uint64_t> result;
  for (const auto& entry : snapshots_) {
    result.insert(entry.second.begin(), entry.second.end());
  }
  return result;
}

std::size_t SnapshotManager::ActiveSnapshotCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return snapshots_.size();
}

Status SnapshotManager::DeleteFileIfUnpinned(
    uint64_t file_number, const std::function<Status()>& delete_action) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (IsPinnedLocked(file_number)) {
    return Status::Busy("BlobFile " + std::to_string(file_number) +
                        " is pinned by an active read snapshot");
  }
  if (!delete_action) {
    return Status::InvalidArgument("DeleteFileIfUnpinned: null action");
  }
  return delete_action();
}

}  // namespace titan
