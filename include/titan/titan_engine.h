#pragma once

#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>

#include "titan/blob_manager.h"
#include "titan/discard_stats.h"
#include "titan/gc_engine.h"
#include "titan/lsm_store.h"
#include "titan/snapshot.h"

namespace titan {

struct TitanOptions {
  // Directory that holds immutable BlobFile*.titan files.
  std::string blob_directory;

  // User values whose size is >= blob_threshold are separated into BlobFiles;
  // smaller values are encoded inline in the LSM value.
  uint64_t blob_threshold = 128;

  uint64_t max_blob_file_size = 64ULL * 1024 * 1024;
  std::size_t block_payload_target = 4096;
  bool sync_blob_files_on_finish = true;

  GcOptions gc;
};

struct EngineStats {
  uint64_t blob_files_created_bytes = 0;
  uint64_t blob_files_reclaimed_bytes = 0;
  std::size_t blob_file_count = 0;
  std::size_t lsm_key_count = 0;
  std::size_t gc_pending_cleanup = 0;
  std::size_t tracked_gc_files = 0;
};

// Embeddable Titan-style KV engine: separation policy, compaction-driven
// discard accounting, snapshot-aware GC selection and optimistic write-back.
// The LSM itself is an in-memory latest-version store; all BlobFile data is
// persisted under TitanOptions::blob_directory.
class TitanEngine {
 public:
  explicit TitanEngine(TitanOptions options);
  ~TitanEngine();
  TitanEngine(const TitanEngine&) = delete;
  TitanEngine& operator=(const TitanEngine&) = delete;

  Status Open();

  // User-facing KV API. Put applies the inline-vs-blob separation policy.
  Status Put(std::string_view key, std::string_view value);
  Status Delete(std::string_view key);
  Status Get(std::string_view key, std::string* value);

  // Read snapshots pin the BlobFile set visible at acquisition and keep GC
  // from selecting/deleting those files until ReleaseSnapshot.
  uint64_t AcquireSnapshot();
  void ReleaseSnapshot(uint64_t snapshot_id);
  std::size_t ActiveSnapshotCount() const;

  // Drain obsolete BlobIndexes from the LSM and feed the Compaction callback
  // into the discard tracker. Returns the number of indexes reported.
  std::size_t RunCompaction();

  // One selector + GC + cleanup pass.
  GcRunReport RunGcOnce();

  // Repeated compaction/GC rounds until no batch is selected and no cleanup is
  // pending (or max_rounds is reached). Returns the last report.
  GcRunReport RunGcToConvergence(int max_rounds = 10000);

  // Finish the active append file so every BlobFile is immutable.
  Status FlushBlobFiles();

  // Verify that every BlobIndex currently in the LSM resolves to a readable
  // record with valid CRC and matching key. Returns the number of pointers
  // checked; a non-OK status describes the first violation.
  Status VerifyAllBlobPointers(std::size_t* checked = nullptr);

  EngineStats GetStats() const;

  BlobManager& blobs() { return blobs_; }
  const BlobManager& blobs() const { return blobs_; }
  LsmStore& lsm() { return lsm_; }
  DiscardTracker& discard_stats() { return discard_; }
  const DiscardTracker& discard_stats() const { return discard_; }
  SnapshotManager& snapshots() { return snapshots_; }
  GcEngine& gc() { return *gc_engine_; }
  const TitanOptions& options() const { return options_; }

 private:
  BlobManagerOptions MakeBlobManagerOptions() const;
  Status GetWithGate(std::string_view key, std::string* value);

  TitanOptions options_;
  BlobManager blobs_;
  LsmStore lsm_;
  DiscardTracker discard_;
  SnapshotManager snapshots_;
  mutable std::shared_mutex read_gate_;
  std::unique_ptr<GcEngine> gc_engine_;
  bool opened_ = false;
};

}  // namespace titan
