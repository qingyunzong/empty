#include "mini_blobdb/blobdb.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>

#include "blob_file.hpp"
#include "compression.hpp"

namespace mini_blobdb {

namespace fs = std::filesystem;

namespace {

class DefaultSystemClock final : public SystemClock {
 public:
  std::uint64_t NowMillis() const override {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
  }
};

DefaultSystemClock g_default_clock;

}  // namespace

std::uint64_t SystemClock::NowMillis() const {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

struct BlobDB::Impl {
  struct FileState {
    BlobFileInfo info;
    std::unique_ptr<BlobFileWriter> writer;
  };

  mutable std::mutex mutex;
  std::string directory;
  BlobFilePinner* pinner = nullptr;
  const Clock* clock = nullptr;

  std::map<std::uint64_t, FileState> files;
  std::uint64_t next_file_number = 1;
  std::uint64_t active_file_number = 0;

  std::map<std::uint64_t, GarbageStats> ledger;
  bool transaction_active = false;
  std::map<std::uint64_t, GarbageStats> staged_garbage;

  std::set<std::uint64_t> active_snapshot_seqs;
  std::set<std::uint64_t> pending_deletions;

  std::uint64_t OldestSnapshot() const {
    if (active_snapshot_seqs.empty()) {
      return 0;
    }
    return *active_snapshot_seqs.begin();
  }
};

BlobDB::BlobDB() : impl_(std::make_unique<Impl>()) {}

BlobDB::~BlobDB() {
  Close();
}

Status BlobDB::Open(const std::string& path,
                    const BlobDBOptions& options,
                    BlobFilePinner* pinner,
                    const Clock* clock) {
  if (options.garbage_collection_force_threshold < 0.0 ||
      options.garbage_collection_force_threshold > 1.0 ||
      options.garbage_collection_age_cutoff < 0.0 ||
      options.garbage_collection_age_cutoff > 1.0) {
    return Status::InvalidArgument("GC thresholds must be within [0.0, 1.0]");
  }
  std::error_code error;
  fs::create_directories(path, error);
  if (error) {
    return Status::IOError("cannot create blob directory: " +
                           error.message());
  }

  std::lock_guard<std::mutex> lock(impl_->mutex);
  options_ = options;
  impl_->clock = clock != nullptr ? clock : &g_default_clock;
  clock_ = impl_->clock;
  impl_->pinner = pinner;
  impl_->directory = path;
  impl_->files.clear();
  impl_->ledger.clear();
  impl_->pending_deletions.clear();
  impl_->active_snapshot_seqs.clear();
  impl_->next_file_number = 1;
  impl_->active_file_number = 0;

  // Discover pre-existing sealed blob files.
  for (const auto& entry : fs::directory_iterator(path, error)) {
    if (error) {
      return Status::IOError("cannot list blob directory: " +
                             error.message());
    }
    if (!entry.is_regular_file() || entry.path().extension() != ".blob") {
      continue;
    }
    const std::string stem = entry.path().stem().string();
    try {
      const std::uint64_t number =
          static_cast<std::uint64_t>(std::stoull(stem));
      Impl::FileState state;
      state.info.file_number = number;
      state.info.file_size = static_cast<std::uint64_t>(entry.file_size());
      state.info.sealed = true;
      state.info.deleted = false;
      impl_->files.emplace(number, std::move(state));
      impl_->next_file_number =
          std::max(impl_->next_file_number, number + 1);
    } catch (const std::exception&) {
      return Status::Corruption("malformed blob file name: " +
                                entry.path().string());
    }
  }
  return Status::Ok();
}

Status BlobDB::Close() {
  if (!impl_) {
    return Status::Ok();
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  for (auto& pair : impl_->files) {
    if (pair.second.writer && pair.second.writer->is_open()) {
      pair.second.writer->Close();
    }
  }
  impl_->files.clear();
  impl_->active_file_number = 0;
  return Status::Ok();
}

std::string BlobDB::BlobFilePath(std::uint64_t file_number) const {
  return (fs::path(impl_->directory) / BlobFileName(file_number)).string();
}

Status BlobDB::WriteBlobRecord(const std::string& key,
                               const std::string& value,
                               std::uint64_t expiration,
                               BlobIndex* out_index) {
  if (out_index == nullptr) {
    return Status::InvalidArgument("out_index must not be null");
  }
  CompressionType stored_compression = CompressionType::kNone;
  std::string stored_payload;
  Status encode_status =
      EncodePayload(options_.compression, value, &stored_compression,
                    &stored_payload);
  if (!encode_status.ok()) {
    return encode_status;
  }

  std::lock_guard<std::mutex> lock(impl_->mutex);

  // Roll over when appending would push a non-empty active file past the
  // size limit. An already-empty file always accepts the record, even if the
  // record itself is larger than the limit (no useful splitting exists below
  // the record granularity).
  auto create_active_file = [&]() -> Status {
    impl_->active_file_number = impl_->next_file_number++;
    Impl::FileState state;
    state.info.file_number = impl_->active_file_number;
    state.writer = std::make_unique<BlobFileWriter>();
    Status status = state.writer->Create(impl_->directory,
                                         impl_->active_file_number);
    if (!status.ok()) {
      return status;
    }
    impl_->files.emplace(impl_->active_file_number, std::move(state));
    return Status::Ok();
  };

  if (impl_->active_file_number == 0) {
    Status status = create_active_file();
    if (!status.ok()) {
      return status;
    }
  } else {
    auto it = impl_->files.find(impl_->active_file_number);
    const bool must_roll =
        it == impl_->files.end() || !it->second.writer ||
        !it->second.writer->is_open() ||
        (it->second.info.file_size > kBlobHeaderSize &&
         it->second.info.file_size + stored_payload.size() + 64ULL >
             options_.blob_file_size_limit);
    if (must_roll) {
      if (it != impl_->files.end() && it->second.writer) {
        Status seal_status = it->second.writer->Seal();
        if (!seal_status.ok()) {
          return seal_status;
        }
        it->second.info.sealed = true;
        it->second.info.file_size = it->second.writer->file_size();
        it->second.writer.reset();
      }
      Status status = create_active_file();
      if (!status.ok()) {
        return status;
      }
    }
  }

  auto& active = impl_->files.at(impl_->active_file_number);
  const std::uint64_t record_file_number = impl_->active_file_number;
  std::uint64_t offset = 0;
  std::uint64_t stored_size = 0;
  std::uint32_t record_crc = 0;
  Status status = active.writer->Append(key, stored_payload,
                                        stored_compression, expiration,
                                        &offset, &stored_size, &record_crc);
  if (!status.ok()) {
    return status;
  }
  active.info.file_size = active.writer->file_size();
  active.info.sealed = false;

  // If this single record pushed the file to its limit, seal it now so the
  // next record starts a fresh file and the full file becomes a GC candidate.
  if (active.info.file_size >= options_.blob_file_size_limit) {
    Status seal_status = active.writer->Seal();
    if (!seal_status.ok()) {
      return seal_status;
    }
    active.info.sealed = true;
    active.info.file_size = active.writer->file_size();
    active.writer.reset();
    impl_->active_file_number = 0;
  }

  *out_index = BlobIndex::MakeBlob(record_file_number, offset,
                                   stored_size, record_crc,
                                   stored_compression, expiration);
  return Status::Ok();
}

Status BlobDB::ReadBlobRecord(const BlobIndex& index,
                              std::string* value_out,
                              bool* expired_out) {
  if (!index.IsExternal()) {
    return Status::InvalidArgument("index is not an external blob reference");
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto it = impl_->files.find(index.blob_file_number);
  if (it == impl_->files.end() || it->second.info.deleted) {
    return Status::NotFound("blob file no longer exists");
  }
  std::error_code exists_error;
  if (!fs::exists(BlobFilePath(index.blob_file_number), exists_error)) {
    return Status::NotFound("blob file no longer exists on disk");
  }

  BlobFileReader reader;
  Status status =
      reader.Open(BlobFilePath(index.blob_file_number),
                  index.blob_file_number);
  if (!status.ok()) {
    return status;
  }
  BlobRecord record;
  status = reader.ReadAt(index.offset, &record);
  if (!status.ok()) {
    return status;
  }
  if (record.stored_size != index.size || record.crc != index.crc ||
      record.compression != index.compression) {
    return Status::Corruption("blob index does not match stored record");
  }
  *value_out = std::move(record.value);
  if (expired_out != nullptr) {
    *expired_out =
        index.expiration != 0 && impl_->clock->NowMillis() >= index.expiration;
  }
  return Status::Ok();
}

Status BlobDB::ScanBlobFile(std::uint64_t file_number,
                            RecordCallback callback) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto it = impl_->files.find(file_number);
  if (it == impl_->files.end() || it->second.info.deleted) {
    return Status::NotFound("blob file not found");
  }
  BlobFileReader reader;
  Status status =
      reader.Open(BlobFilePath(file_number), file_number);
  if (!status.ok()) {
    return status;
  }
  return reader.ForEachRecord(callback);
}

void BlobDB::BeginGarbageTransaction() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->transaction_active = true;
  impl_->staged_garbage.clear();
}

void BlobDB::AddGarbage(std::uint64_t file_number, std::uint64_t count,
                        std::uint64_t bytes) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (!impl_->transaction_active) {
    throw std::logic_error(
        "AddGarbage called outside a garbage transaction");
  }
  auto& stats = impl_->staged_garbage[file_number];
  stats.garbage_count += count;
  stats.garbage_bytes += bytes;
}

Status BlobDB::CommitGarbage() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (!impl_->transaction_active) {
    return Status::InvalidArgument("no active garbage transaction");
  }
  for (const auto& pair : impl_->staged_garbage) {
    auto& target = impl_->ledger[pair.first];
    target.garbage_count += pair.second.garbage_count;
    target.garbage_bytes += pair.second.garbage_bytes;
  }
  impl_->staged_garbage.clear();
  impl_->transaction_active = false;
  return Status::Ok();
}

Status BlobDB::RollbackGarbage() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (!impl_->transaction_active) {
    return Status::InvalidArgument("no active garbage transaction");
  }
  impl_->staged_garbage.clear();
  impl_->transaction_active = false;
  return Status::Ok();
}

GarbageStats BlobDB::GetGarbageStats(std::uint64_t file_number) const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto it = impl_->ledger.find(file_number);
  if (it == impl_->ledger.end()) {
    return GarbageStats{};
  }
  return it->second;
}

std::map<std::uint64_t, GarbageStats> BlobDB::GetAllGarbageStats() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->ledger;
}

void BlobDB::ResetGarbageStats(std::uint64_t file_number) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->ledger.erase(file_number);
}

std::uint64_t BlobDB::TotalBlobBytes() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  std::uint64_t total = 0;
  for (const auto& pair : impl_->files) {
    if (!pair.second.info.deleted) {
      total += pair.second.info.file_size;
    }
  }
  return total;
}

std::vector<std::uint64_t> BlobDB::PickGCCandidates() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);

  struct Candidate {
    std::uint64_t file_number;
    std::uint64_t file_size;
    std::uint64_t garbage_bytes;
    bool forced;
  };

  std::vector<Candidate> candidates;
  std::uint64_t total_bytes = 0;
  for (const auto& pair : impl_->files) {
    const auto& info = pair.second.info;
    const bool still_writable =
        pair.second.writer && pair.second.writer->is_open();
    if (info.deleted || still_writable) {
      continue;  // Active (still appending) files are never GC targets.
    }
    total_bytes += info.file_size;
    std::uint64_t garbage_bytes = 0;
    auto ledger_it = impl_->ledger.find(pair.first);
    if (ledger_it != impl_->ledger.end()) {
      garbage_bytes = ledger_it->second.garbage_bytes;
    }
    const double ratio =
        info.file_size == 0
            ? 0.0
            : static_cast<double>(garbage_bytes) /
                  static_cast<double>(info.file_size);
    const bool forced =
        ratio >= options_.garbage_collection_force_threshold &&
        garbage_bytes > 0;
    candidates.push_back(
        Candidate{pair.first, info.file_size, garbage_bytes, forced});
  }

  // map iteration already yields oldest-first file numbers.
  std::vector<std::uint64_t> selected;
  std::set<std::uint64_t> chosen;
  const std::uint64_t age_budget =
      static_cast<std::uint64_t>(
          static_cast<double>(total_bytes) *
          options_.garbage_collection_age_cutoff);

  std::uint64_t cumulative = 0;
  for (const auto& candidate : candidates) {
    if (candidate.forced) {
      if (chosen.insert(candidate.file_number).second) {
        selected.push_back(candidate.file_number);
      }
      continue;
    }
    if (cumulative <= age_budget && candidate.garbage_bytes > 0) {
      if (chosen.insert(candidate.file_number).second) {
        selected.push_back(candidate.file_number);
      }
      cumulative += candidate.file_size;
    }
  }
  return selected;
}

Status BlobDB::RewriteBlobFile(std::uint64_t file_number,
                               RelocateCallback relocator) {
  // Snapshot the file metadata under the lock, then perform file IO without
  // holding the mutex so concurrent readers of other files remain available.
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->files.find(file_number);
    if (it == impl_->files.end() || it->second.info.deleted) {
      return Status::NotFound("blob file not found for GC");
    }
    if (it->second.writer && it->second.writer->is_open()) {
      return Status::InvalidArgument("only sealed blob files can be rewritten");
    }
  }

  std::vector<BlobRecord> survivors;
  Status scan_status = ScanBlobFile(
      file_number,
      [&](const BlobRecord& record, std::uint64_t /*offset*/) {
        if (record.expiration != 0 &&
            impl_->clock->NowMillis() >= record.expiration) {
          return true;  // Expired: drop during forward rewrite.
        }
        survivors.push_back(record);
        return true;
      });
  if (!scan_status.ok()) {
    return scan_status;
  }

  // Relocate survivors into fresh blob files. Every relocation updates the
  // LSM pointer before the old file is eligible for deletion; any failure
  // aborts with the old file fully intact.
  for (const BlobRecord& record : survivors) {
    BlobIndex new_index;
    Status write_status = WriteBlobRecord(record.key, record.value,
                                          record.expiration, &new_index);
    if (!write_status.ok()) {
      return write_status;
    }
    Status relocate_status = relocator(record, new_index);
    if (!relocate_status.ok()) {
      return relocate_status;
    }
  }

  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ledger.erase(file_number);
  }
  return EvictBlobFile(file_number);
}

Status BlobDB::EvictBlobFile(std::uint64_t file_number) {
  bool pinned = false;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
  auto it = impl_->files.find(file_number);
  if (it == impl_->files.end() || it->second.info.deleted) {
    return Status::NotFound("blob file already evicted");
  }
  }

  // The pinner may call back into BlobDB (e.g. OldestSnapshotSeq), so it must
  // run without the internal mutex held to avoid self-deadlock.
  if (impl_->pinner != nullptr) {
    pinned = impl_->pinner->IsBlobFilePinned(file_number);
  }
  if (pinned) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // Re-check existence: the file could theoretically be evicted elsewhere.
    if (impl_->files.find(file_number) == impl_->files.end()) {
      return Status::NotFound("blob file already evicted");
    }
    impl_->pending_deletions.insert(file_number);
    return Status::Ok();
  }

  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->files.find(file_number);
    if (it == impl_->files.end() || it->second.info.deleted) {
      return Status::NotFound("blob file already evicted");
    }
    if (it->second.writer && it->second.writer->is_open()) {
      it->second.writer->Close();
    }
  }

  std::error_code error;
  fs::remove(BlobFilePath(file_number), error);
  if (error) {
    return Status::IOError("failed to delete blob file: " +
                           error.message());
  }

  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto removed = impl_->files.find(file_number);
  if (removed != impl_->files.end()) {
    impl_->files.erase(removed);
  }
  impl_->pending_deletions.erase(file_number);
  impl_->ledger.erase(file_number);
  return Status::Ok();
}

Status BlobDB::ReconsiderPendingDeletions() {
  std::vector<std::uint64_t> candidates;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    candidates.assign(impl_->pending_deletions.begin(),
                      impl_->pending_deletions.end());
  }
  for (std::uint64_t file_number : candidates) {
    Status status = EvictBlobFile(file_number);
    if (!status.ok() && !status.IsNotFound()) {
      return status;
    }
  }
  return Status::Ok();
}

void BlobDB::RegisterSnapshot(std::uint64_t snapshot_seq) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->active_snapshot_seqs.insert(snapshot_seq);
}

void BlobDB::ReleaseSnapshot(std::uint64_t snapshot_seq) {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->active_snapshot_seqs.erase(snapshot_seq);
  }
  ReconsiderPendingDeletions();
}

std::uint64_t BlobDB::OldestSnapshotSeq() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->OldestSnapshot();
}

std::vector<std::uint64_t> BlobDB::LiveSnapshotSeqs() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return std::vector<std::uint64_t>(impl_->active_snapshot_seqs.begin(),
                                    impl_->active_snapshot_seqs.end());
}

std::vector<BlobFileInfo> BlobDB::ListBlobFiles() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  std::vector<BlobFileInfo> result;
  result.reserve(impl_->files.size());
  for (const auto& pair : impl_->files) {
    result.push_back(pair.second.info);
  }
  return result;
}

bool BlobDB::BlobFileExists(std::uint64_t file_number) const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto it = impl_->files.find(file_number);
  return it != impl_->files.end() && !it->second.info.deleted;
}

bool BlobDB::IsPendingDeletionForTest(std::uint64_t file_number) const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->pending_deletions.count(file_number) != 0;
}

std::uint64_t BlobDB::NextFileNumberForTest() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->next_file_number;
}

Status BlobDB::SealActiveFileForTest() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->active_file_number == 0) {
    return Status::Ok();
  }
  auto it = impl_->files.find(impl_->active_file_number);
  if (it == impl_->files.end() || !it->second.writer ||
      !it->second.writer->is_open()) {
    return Status::Ok();
  }
  Status status = it->second.writer->Seal();
  if (!status.ok()) {
    return status;
  }
  it->second.info.sealed = true;
  it->second.info.file_size = it->second.writer->file_size();
  it->second.writer.reset();
  impl_->active_file_number = 0;
  return Status::Ok();
}

}  // namespace mini_blobdb
