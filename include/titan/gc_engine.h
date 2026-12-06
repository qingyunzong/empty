#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>
#include <vector>

#include "titan/blob_file.h"
#include "titan/blob_manager.h"
#include "titan/discard_stats.h"
#include "titan/gc_selector.h"
#include "titan/lsm_store.h"
#include "titan/snapshot.h"

namespace titan {

struct GcOptions {
  GcBatchOptions batch;
};

struct GcRunReport {
  Status status = Status::OK();
  std::vector<uint64_t> selected_files;
  std::vector<uint64_t> deleted_files;
  std::vector<uint64_t> deferred_files;

  uint64_t scanned_records = 0;
  uint64_t stale_records = 0;       // Pointer no longer matches the record.
  uint64_t live_records = 0;        // Record still referenced by LSM.
  uint64_t rewritten_records = 0;   // Values copied to a new BlobFile.
  uint64_t cas_succeeded = 0;       // Write-back installed the new pointer.
  uint64_t cas_conflicts = 0;       // CAS lost a concurrent update/delete.
  uint64_t rewrite_value_bytes = 0;
};

// Background GC: selects a batch of high-discard files, scans each record,
// validates it against the current LSM pointer, rewrites live values and
// installs new BlobIndexes via optimistic compare-and-swap. Old files are
// physically removed only after processing and once no snapshot pins them.
class GcEngine {
 public:
  GcEngine(BlobManager* blobs, LsmStore* lsm, DiscardTracker* stats,
           SnapshotManager* snapshots, GcOptions options);

  // Serializes concurrent GC invocations (only one GC pass at a time).
  GcRunReport RunOnce();

  std::size_t PendingCleanupCount() const;

  // Optional gate held shared by point reads and exclusive during file
  // deletion, closing the resolve-vs-unlink TOCTOU window.
  void SetReadGate(std::shared_mutex* read_gate) { read_gate_ = read_gate; }

  // Test/observability hooks. record_hook runs for every scanned record before
  // the LSM validation; pre_cas_hook runs after the rewrite but immediately
  // before the optimistic CAS.
  void SetRecordHook(std::function<void(const BlobRecord&)> hook) {
    record_hook_ = std::move(hook);
  }
  void SetPreCasHook(
      std::function<void(const std::string& key, const BlobIndex& old_index,
                         const BlobIndex& new_index)>
          hook) {
    pre_cas_hook_ = std::move(hook);
  }

 private:
  void ProcessFile(uint64_t file_number, GcRunReport* report);
  void RunCleanup(GcRunReport* report);

  BlobManager* blobs_;
  LsmStore* lsm_;
  DiscardTracker* stats_;
  SnapshotManager* snapshots_;
  GcOptions options_;
  std::shared_mutex* read_gate_ = nullptr;

  std::mutex run_mutex_;
  mutable std::mutex state_mutex_;
  std::unordered_set<uint64_t> processed_files_;

  std::function<void(const BlobRecord&)> record_hook_;
  std::function<void(const std::string&, const BlobIndex&, const BlobIndex&)>
      pre_cas_hook_;
};

}  // namespace titan
