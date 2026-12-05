#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mini_blobdb {

// ---------------------------------------------------------------------------
// Status: lightweight error code used by every public operation.
// ---------------------------------------------------------------------------
enum class StatusCode : std::uint8_t {
  kOk = 0,
  kNotFound,
  kCorruption,
  kInvalidArgument,
  kIOError,
  kAborted,
};

class Status {
 public:
  Status() = default;
  Status(StatusCode code, std::string message)
      : code_(code), message_(std::move(message)) {}

  static Status Ok() { return Status(); }
  static Status NotFound(std::string msg = "not found") {
    return Status(StatusCode::kNotFound, std::move(msg));
  }
  static Status Corruption(std::string msg) {
    return Status(StatusCode::kCorruption, std::move(msg));
  }
  static Status InvalidArgument(std::string msg) {
    return Status(StatusCode::kInvalidArgument, std::move(msg));
  }
  static Status IOError(std::string msg) {
    return Status(StatusCode::kIOError, std::move(msg));
  }
  static Status Aborted(std::string msg) {
    return Status(StatusCode::kAborted, std::move(msg));
  }

  bool ok() const { return code_ == StatusCode::kOk; }
  bool IsNotFound() const { return code_ == StatusCode::kNotFound; }
  bool IsCorruption() const { return code_ == StatusCode::kCorruption; }
  StatusCode code() const { return code_; }
  const std::string& message() const { return message_; }
  std::string ToString() const;

 private:
  StatusCode code_ = StatusCode::kOk;
  std::string message_;
};

// ---------------------------------------------------------------------------
// Compression of external blob payloads.
// ---------------------------------------------------------------------------
enum class CompressionType : std::uint8_t {
  kNone = 0,
  kLz77 = 1,
};

// ---------------------------------------------------------------------------
// BlobIndex: the compact reference stored inside the LSM tree.
//
// Four shapes are supported:
//   * kInline    - small value kept directly in the LSM.
//   * kInlineTTL - small value with an absolute expiration timestamp.
//   * kBlob      - external blob reference (optionally compressed, optional
//                  TTL), carrying file number, offset, size and record CRC.
//   * kDeletion  - tombstone, optionally expiring (TTL delete marker).
// ---------------------------------------------------------------------------
enum class BlobIndexType : std::uint8_t {
  kInline = 1,
  kInlineTTL = 2,
  kBlob = 3,
  kDeletion = 4,
};

struct BlobIndex {
  BlobIndexType type = BlobIndexType::kInline;

  // kInline / kInlineTTL payload kept inside the LSM.
  std::string inline_value;

  // External blob reference fields (kBlob).
  std::uint64_t blob_file_number = 0;
  std::uint64_t offset = 0;
  std::uint64_t size = 0;  // stored (possibly compressed) length.
  std::uint32_t crc = 0;   // record-level CRC32 of the blob record.
  CompressionType compression = CompressionType::kNone;

  // Absolute expiration timestamp in milliseconds since the engine epoch.
  // Zero means "never expires". Valid for kInlineTTL, kBlob and kDeletion.
  std::uint64_t expiration = 0;

  static BlobIndex MakeInline(std::string value);
  static BlobIndex MakeInlineTTL(std::string value,
                                 std::uint64_t expiration);
  static BlobIndex MakeBlob(std::uint64_t file_number, std::uint64_t offset,
                            std::uint64_t size, std::uint32_t crc,
                            CompressionType compression,
                            std::uint64_t expiration = 0);
  static BlobIndex MakeDeletion(std::uint64_t expiration = 0);

  bool IsExternal() const { return type == BlobIndexType::kBlob; }
  bool IsExpired(std::uint64_t now_ms) const {
    return expiration != 0 && now_ms >= expiration;
  }

  // Deterministic little-endian wire encoding (versioned with a leading byte).
  std::string Encode() const;
  static Status Decode(const std::string& encoded, BlobIndex* out);
};

// Garbage ledger bookkeeping for a single blob file.
struct GarbageStats {
  std::uint64_t garbage_count = 0;
  std::uint64_t garbage_bytes = 0;
};

// A physical blob file as seen by the storage layer.
struct BlobFileInfo {
  std::uint64_t file_number = 0;
  std::uint64_t file_size = 0;
  bool sealed = false;
  bool deleted = false;
};

// ---------------------------------------------------------------------------
// Options controlling value separation, compaction accounting and GC.
// ---------------------------------------------------------------------------
struct BlobDBOptions {
  // Values strictly larger than this go to blob files; smaller stay inline.
  std::size_t min_blob_size = 32;

  // A blob file is rolled over once it reaches this many bytes.
  std::uint64_t blob_file_size_limit = 1ULL << 20;  // 1 MiB default.

  // Payload compression for external blobs.
  CompressionType compression = CompressionType::kNone;

  // Fraction (0.0 .. 1.0) of garbage bytes at which a file is force-GC'd even
  // if it is not among the oldest files.
  double garbage_collection_force_threshold = 0.25;

  // Only the oldest files whose cumulative size is within this fraction of the
  // total blob size are eligible for age-based (non-forced) GC.
  double garbage_collection_age_cutoff = 0.25;

  // When true, KVEngine::Compact() automatically schedules GC for eligible
  // files once the ledger is updated.
  bool enable_garbage_collection = true;
};

// Abstract clock so tests can drive TTL deterministically.
class Clock {
 public:
  virtual ~Clock() = default;
  virtual std::uint64_t NowMillis() const = 0;
};

class SystemClock : public Clock {
 public:
  std::uint64_t NowMillis() const override;
};

// ---------------------------------------------------------------------------
// BlobFilePinner: supplied by the embedding LSM engine. The blob layer asks
// whether any live read snapshot still needs a physical blob file, so a file
// that was fully rewritten must be retained until every referencing snapshot
// is released.
// ---------------------------------------------------------------------------
class BlobFilePinner {
 public:
  virtual ~BlobFilePinner() = default;
  virtual bool IsBlobFilePinned(std::uint64_t blob_file_number) const = 0;
};

class BlobRecord;

// ---------------------------------------------------------------------------
// BlobDB: append-only blob file storage + garbage ledger + GC orchestration.
// It knows nothing about the LSM key layout; the embedding engine drives
// record relocation through the pinner / callback hooks.
// ---------------------------------------------------------------------------
class BlobDB {
 public:
  BlobDB();
  ~BlobDB();

  BlobDB(const BlobDB&) = delete;
  BlobDB& operator=(const BlobDB&) = delete;

  // Opens (or creates) a blob directory. Existing blob files are discovered
  // and validated lazily on read.
  Status Open(const std::string& path, const BlobDBOptions& options,
              BlobFilePinner* pinner, const Clock* clock);
  Status Close();

  const BlobDBOptions& options() const { return options_; }
  std::uint64_t NowMillis() const { return clock_->NowMillis(); }

  // Appends a record. The value is compressed when configured. `key` is stored
  // alongside the payload so files can be scanned during GC. On success the
  // returned index is a fully populated external BlobIndex.
  Status WriteBlobRecord(const std::string& key, const std::string& value,
                         std::uint64_t expiration, BlobIndex* out_index);

  // Reads and validates (magic/length/CRC) the record referenced by `index`.
  // Expired records surface via `expired_out`. Decompression is applied
  // according to the stored compression flag.
  Status ReadBlobRecord(const BlobIndex& index, std::string* value_out,
                        bool* expired_out);

  // Scans every record still physically present in a blob file. The callback
  // may return false to stop early. Truncated/torn trailing data returns
  // kCorruption (a fully sealed file always ends with the EOF marker).
  using RecordCallback =
      std::function<bool(const BlobRecord& record, std::uint64_t offset)>;
  Status ScanBlobFile(std::uint64_t file_number, RecordCallback callback);

  // -- Garbage ledger -------------------------------------------------------

  // Transactional accumulator. All deltas recorded between
  // BeginGarbageTransaction() and CommitGarbage() are staged and discarded on
  // RollbackGarbage(), so a failed compaction never pollutes the ledger.
  void BeginGarbageTransaction();
  void AddGarbage(std::uint64_t file_number, std::uint64_t count,
                  std::uint64_t bytes);
  Status CommitGarbage();
  Status RollbackGarbage();

  GarbageStats GetGarbageStats(std::uint64_t file_number) const;
  std::map<std::uint64_t, GarbageStats> GetAllGarbageStats() const;
  void ResetGarbageStats(std::uint64_t file_number);

  // -- Garbage collection ---------------------------------------------------

  // Selects candidate files: oldest-first within the age cutoff, plus any
  // file whose garbage ratio meets the force threshold.
  std::vector<std::uint64_t> PickGCCandidates() const;

  // Rewrites the still-referenced, non-expired records of `file_number` into
  // fresh blob files. `relocator` is invoked once per surviving record and
  // must atomically update the corresponding LSM pointer (returning non-ok
  // aborts the GC without touching old files or the ledger).
  using RelocateCallback =
      std::function<Status(const BlobRecord& old_record,
                           const BlobIndex& new_index)>;
  Status RewriteBlobFile(std::uint64_t file_number,
                         RelocateCallback relocator);

  // Deletes an obsolete file immediately, or retains it (pending deletion)
  // while the pinner reports an active snapshot. Re-evaluated automatically
  // whenever snapshots are released.
  Status EvictBlobFile(std::uint64_t file_number);
  Status ReconsiderPendingDeletions();

  // -- Snapshots ------------------------------------------------------------
  void RegisterSnapshot(std::uint64_t snapshot_seq);
  void ReleaseSnapshot(std::uint64_t snapshot_seq);
  std::uint64_t OldestSnapshotSeq() const;
  std::vector<std::uint64_t> LiveSnapshotSeqs() const;

  // -- Introspection for tests / embedders ----------------------------------
  std::vector<BlobFileInfo> ListBlobFiles() const;
  bool BlobFileExists(std::uint64_t file_number) const;
  bool IsPendingDeletionForTest(std::uint64_t file_number) const;
  std::uint64_t TotalBlobBytes() const;
  std::string BlobFilePath(std::uint64_t file_number) const;
  std::uint64_t NextFileNumberForTest() const;
  // Seals the currently open append file so tests (and embedders that want
  // explicit file boundaries) can force rollover.
  Status SealActiveFileForTest();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  BlobDBOptions options_;
  const Clock* clock_ = nullptr;
};

// A record as decoded from a blob file during scans / GC.
struct BlobRecord {
  std::string key;
  std::string value;  // decompressed payload.
  std::uint64_t offset = 0;
  std::uint64_t stored_size = 0;
  std::uint32_t crc = 0;
  CompressionType compression = CompressionType::kNone;
  std::uint64_t expiration = 0;
};

// ---------------------------------------------------------------------------
// Snapshot handle (RAII). Destruction unregisters the snapshot and
// re-evaluates blob files that were awaiting snapshot release.
// ---------------------------------------------------------------------------
class Snapshot {
 public:
  Snapshot() = default;
  Snapshot(std::uint64_t seq, BlobDB* blob_db);
  Snapshot(Snapshot&& other) noexcept;
  Snapshot& operator=(Snapshot&& other) noexcept;
  Snapshot(const Snapshot&) = delete;
  Snapshot& operator=(const Snapshot&) = delete;
  ~Snapshot();

  std::uint64_t seq() const { return seq_; }
  bool valid() const { return blob_db_ != nullptr; }
  void Reset();

 private:
  std::uint64_t seq_ = 0;
  BlobDB* blob_db_ = nullptr;
};

// ---------------------------------------------------------------------------
// KVEngine: a minimal versioned LSM stand-in that owns a BlobDB. It stores
// encoded BlobIndex values keyed by user key, exposes snapshot-safe reads and
// drives compaction accounting plus automatic garbage collection.
// ---------------------------------------------------------------------------
struct KVEntry {
  std::uint64_t seq = 0;
  BlobIndex index;
};

struct KVReadResult {
  BlobIndex index;
  bool found = false;
};

class KVEngine : public BlobFilePinner {
 public:
  KVEngine();
  ~KVEngine() override;

  Status Open(const std::string& path, const BlobDBOptions& options);
  Status Open(const std::string& path, const BlobDBOptions& options,
              std::unique_ptr<Clock> clock);
  Status Close();

  // Writes. ttl_ms == 0 means no expiration; otherwise it is a relative TTL
  // measured from the current clock time.
  Status Put(const std::string& key, const std::string& value,
             std::uint64_t ttl_ms = 0);
  Status Delete(const std::string& key, std::uint64_t ttl_ms = 0);

  // Snapshot-safe point lookup. A null snapshot reads the latest committed
  // state. Expired entries behave as NotFound.
  Status Get(const std::string& key, std::string* value,
             const Snapshot* snapshot = nullptr);
  Status GetIndex(const std::string& key, KVReadResult* result,
                  const Snapshot* snapshot = nullptr);

  // Acquires a read snapshot pinned at the current sequence number.
  Snapshot GetSnapshot();
  std::uint64_t LastSequence() const;

  // Compaction: rewrites the versioned map discarding superseded/dead
  // versions and atomically accumulates their blob garbage. When
  // fail_next_compaction is set, the operation aborts before commit, proving
  // rollback leaves both the map and the garbage ledger untouched.
  Status Compact();
  void SetFailNextCompaction(bool fail);

  // Explicit GC over every currently eligible blob file. Compact() invokes
  // this automatically when enable_garbage_collection is set.
  Status RunGarbageCollection();

  // BlobFilePinner: true while any live snapshot may still observe a version
  // that points at the given blob file.
  bool IsBlobFilePinned(std::uint64_t blob_file_number) const override;

  // -- Introspection --------------------------------------------------------
  BlobDB& blob_db() { return *blob_db_; }
  const BlobDB& blob_db() const { return *blob_db_; }
  std::size_t VersionCount() const;
  std::size_t KeyCount() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::unique_ptr<BlobDB> blob_db_;
};

}  // namespace mini_blobdb
