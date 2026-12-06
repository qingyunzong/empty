#include "titan/titan_engine.h"

#include <utility>

namespace titan {

TitanEngine::TitanEngine(TitanOptions options)
    : options_(std::move(options)),
      blobs_(MakeBlobManagerOptions()) {}

TitanEngine::~TitanEngine() = default;

BlobManagerOptions TitanEngine::MakeBlobManagerOptions() const {
  BlobManagerOptions blob_options;
  blob_options.directory = options_.blob_directory;
  blob_options.max_file_size = options_.max_blob_file_size;
  blob_options.block_payload_target = options_.block_payload_target;
  blob_options.sync_on_finish = options_.sync_blob_files_on_finish;
  return blob_options;
}

Status TitanEngine::Open() {
  if (opened_) {
    return Status::AlreadyExists("TitanEngine already opened");
  }
  Status status = blobs_.Open();
  if (!status.ok()) {
    return status;
  }
  blobs_.SetFileCreatedCallback(
      [this](uint64_t file_number, uint64_t file_size) {
        discard_.RegisterFile(file_number, file_size);
      });
  blobs_.SetFileFinishedCallback(
      [this](uint64_t file_number, uint64_t file_size) {
        discard_.RegisterFile(file_number, file_size);
      });
  gc_engine_ =
      std::make_unique<GcEngine>(&blobs_, &lsm_, &discard_, &snapshots_,
                                 options_.gc);
  gc_engine_->SetReadGate(&read_gate_);
  opened_ = true;
  return Status::OK();
}

Status TitanEngine::Put(std::string_view key, std::string_view value) {
  if (!opened_) {
    return Status::IoError("TitanEngine::Put before Open");
  }
  std::string encoded;
  if (static_cast<uint64_t>(value.size()) >= options_.blob_threshold) {
    BlobIndex index;
    Status status = blobs_.WriteRecord(key, value, &index);
    if (!status.ok()) {
      return status;
    }
    encoded = EncodeBlobValue(index);
  } else {
    encoded = EncodeInlineValue(value);
  }
  lsm_.Put(std::string(key), std::move(encoded));
  return Status::OK();
}

Status TitanEngine::Delete(std::string_view key) {
  if (!opened_) {
    return Status::IoError("TitanEngine::Delete before Open");
  }
  lsm_.Delete(std::string(key));
  return Status::OK();
}

Status TitanEngine::Get(std::string_view key, std::string* value) {
  if (value == nullptr) {
    return Status::InvalidArgument("Get: null value out");
  }
  std::shared_lock<std::shared_mutex> gate(read_gate_);
  return GetWithGate(key, value);
}

Status TitanEngine::GetWithGate(std::string_view key, std::string* value) {
  LsmEntry entry;
  if (!lsm_.Get(std::string(key), &entry)) {
    return Status::NotFound("key not present");
  }
  if (entry.deleted) {
    return Status::NotFound("key deleted");
  }

  bool is_blob = false;
  std::string inline_value;
  BlobIndex index;
  Status status =
      DecodeLsmValue(entry.encoded, &is_blob, &inline_value, &index);
  if (!status.ok()) {
    return status;
  }
  if (!is_blob) {
    *value = std::move(inline_value);
    return Status::OK();
  }

  std::shared_ptr<BlobFileReader> reader =
      blobs_.GetCachedReader(index.file_number);
  if (reader == nullptr) {
    return Status::Corruption("Dangling BlobIndex: file " +
                              std::to_string(index.file_number) +
                              " is missing (" + index.DebugString() + ")");
  }
  BlobRecord record;
  status = reader->ReadRecord(index, &record);
  if (!status.ok()) {
    return status;
  }
  if (record.key != key) {
    return Status::Corruption("Blob record key mismatch for key " +
                              std::string(key));
  }
  *value = std::move(record.value);
  return Status::OK();
}

uint64_t TitanEngine::AcquireSnapshot() {
  return snapshots_.Acquire(
      [this]() { return blobs_.FileNumbers(); });
}

void TitanEngine::ReleaseSnapshot(uint64_t snapshot_id) {
  snapshots_.Release(snapshot_id);
}

std::size_t TitanEngine::ActiveSnapshotCount() const {
  return snapshots_.ActiveSnapshotCount();
}

std::size_t TitanEngine::RunCompaction() {
  std::vector<BlobIndex> obsolete = lsm_.DrainObsoleteIndexes();
  DiscardCompactionCallback callback(&discard_);
  for (const BlobIndex& index : obsolete) {
    callback.OnBlobIndexObsolete(index);
  }
  return obsolete.size();
}

GcRunReport TitanEngine::RunGcOnce() {
  return gc_engine_->RunOnce();
}

GcRunReport TitanEngine::RunGcToConvergence(int max_rounds) {
  GcRunReport last_report;
  for (int round = 0; round < max_rounds; ++round) {
    RunCompaction();
    last_report = gc_engine_->RunOnce();
    const bool nothing_selected = last_report.selected_files.empty();
    const bool nothing_deleted = last_report.deleted_files.empty();
    if (nothing_selected && nothing_deleted &&
        gc_engine_->PendingCleanupCount() == 0) {
      return last_report;
    }
  }
  return last_report;
}

Status TitanEngine::FlushBlobFiles() {
  return blobs_.FlushActive();
}

Status TitanEngine::VerifyAllBlobPointers(std::size_t* checked) {
  std::shared_lock<std::shared_mutex> gate(read_gate_);
  std::vector<std::pair<std::string, LsmEntry>> entries = lsm_.Entries();
  std::size_t count = 0;
  for (const auto& [key, entry] : entries) {
    if (entry.deleted) {
      continue;
    }
    bool is_blob = false;
    std::string inline_value;
    BlobIndex index;
    Status status =
        DecodeLsmValue(entry.encoded, &is_blob, &inline_value, &index);
    if (!status.ok()) {
      return status;
    }
    if (!is_blob) {
      continue;
    }
    std::shared_ptr<BlobFileReader> reader =
        blobs_.GetCachedReader(index.file_number);
    if (reader == nullptr) {
      return Status::Corruption("Dangling BlobIndex for key " + key + ": " +
                                index.DebugString());
    }
    BlobRecord record;
    status = reader->ReadRecord(index, &record);
    if (!status.ok()) {
      return Status::Corruption("Unreadable BlobIndex for key " + key +
                                ": " + status.ToString());
    }
    if (record.key != key) {
      return Status::Corruption("Blob record key mismatch for key " + key);
    }
    ++count;
  }
  if (checked != nullptr) {
    *checked = count;
  }
  return Status::OK();
}

EngineStats TitanEngine::GetStats() const {
  EngineStats stats;
  stats.blob_files_created_bytes = blobs_.created_bytes_total();
  stats.blob_files_reclaimed_bytes = blobs_.reclaimed_bytes_total();
  stats.blob_file_count = blobs_.file_count();
  stats.lsm_key_count = lsm_.KeyCount();
  stats.gc_pending_cleanup = gc_engine_ != nullptr
                                 ? gc_engine_->PendingCleanupCount()
                                 : 0U;
  stats.tracked_gc_files = discard_.TrackedFileCount();
  return stats;
}

}  // namespace titan
