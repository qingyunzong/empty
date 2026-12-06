#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "titan/status.h"

namespace titan {

// Tracks active read snapshots. Each snapshot records the set of BlobFile
// numbers that existed when it was acquired; the GC selector excludes those
// files and physical deletion is deferred until every snapshot that pins a
// file has been released.
//
// Lock ordering convention (always acquire in this order):
//   SnapshotManager mutex -> BlobManager mutex (via the file lister / deleter)
class SnapshotManager {
 public:
  // Acquire a snapshot. list_files() is invoked while holding the snapshot
  // mutex so that acquisition is atomic with respect to
  // DeleteFileIfUnpinned().
  uint64_t Acquire(const std::function<std::vector<uint64_t>()>& list_files);

  void Release(uint64_t snapshot_id);

  bool IsFilePinned(uint64_t file_number) const;
  std::unordered_set<uint64_t> PinnedFiles() const;
  std::size_t ActiveSnapshotCount() const;

  // Run delete_action() while holding the snapshot mutex iff no active
  // snapshot pins file_number. Returns Status::Busy (without running the
  // action) when the file is still referenced by a snapshot.
  Status DeleteFileIfUnpinned(uint64_t file_number,
                              const std::function<Status()>& delete_action);

 private:
  bool IsPinnedLocked(uint64_t file_number) const;

  mutable std::mutex mutex_;
  uint64_t next_snapshot_id_ = 1;
  std::unordered_map<uint64_t, std::unordered_set<uint64_t>> snapshots_;
};

// RAII guard that releases a snapshot on scope exit.
class SnapshotLease {
 public:
  SnapshotLease(SnapshotManager& manager, uint64_t snapshot_id)
      : manager_(manager), snapshot_id_(snapshot_id) {}
  ~SnapshotLease() { manager_.Release(snapshot_id_); }

  SnapshotLease(const SnapshotLease&) = delete;
  SnapshotLease& operator=(const SnapshotLease&) = delete;

  uint64_t id() const { return snapshot_id_; }

 private:
  SnapshotManager& manager_;
  uint64_t snapshot_id_;
};

}  // namespace titan
