#include "titan/gc_engine.h"

#include <utility>

namespace titan {

GcEngine::GcEngine(BlobManager* blobs, LsmStore* lsm, DiscardTracker* stats,
                   SnapshotManager* snapshots, GcOptions options)
    : blobs_(blobs),
      lsm_(lsm),
      stats_(stats),
      snapshots_(snapshots),
      options_(std::move(options)) {}

GcRunReport GcEngine::RunOnce() {
  std::lock_guard<std::mutex> run_lock(run_mutex_);
  GcRunReport report;

  const std::vector<FileGcInfo> file_stats = stats_->Snapshot();
  const std::unordered_set<uint64_t> pinned = snapshots_->PinnedFiles();
  report.selected_files =
      GcSelector::Select(file_stats, pinned, options_.batch);

  for (uint64_t file_number : report.selected_files) {
    ProcessFile(file_number, &report);
    if (!report.status.ok()) {
      break;
    }
  }

  if (report.status.ok()) {
    RunCleanup(&report);
  }
  return report;
}

void GcEngine::ProcessFile(uint64_t file_number, GcRunReport* report) {
  std::unique_ptr<BlobFileReader> reader;
  Status open_status = blobs_->OpenReader(file_number, &reader);
  if (!open_status.ok()) {
    report->status = open_status;
    return;
  }

  Status scan_status = reader->Scan([&](const BlobRecord& record) -> bool {
    ++report->scanned_records;
    if (record_hook_) {
      record_hook_(record);
    }

    LsmEntry entry;
    if (!lsm_->Get(record.key, &entry) || entry.deleted) {
      // Key was deleted (or never present in this LSM): the record is garbage.
      ++report->stale_records;
      return true;
    }

    bool is_blob = false;
    std::string inline_value;
    BlobIndex current_index;
    Status decode_status = DecodeLsmValue(entry.encoded, &is_blob,
                                          &inline_value, &current_index);
    if (!decode_status.ok()) {
      report->status = decode_status;
      return false;
    }

    // Optimistic validation: only relocate this record if the LSM still points
    // at exactly the record we are scanning. Any concurrent overwrite/delete
    // has moved the pointer elsewhere (or to an inline value).
    if (!is_blob || current_index != record.index) {
      ++report->stale_records;
      return true;
    }
    ++report->live_records;

    BlobIndex new_index;
    Status write_status =
        blobs_->WriteRecord(record.key, record.value, &new_index);
    if (!write_status.ok()) {
      report->status = write_status;
      return false;
    }
    ++report->rewritten_records;
    report->rewrite_value_bytes += record.value.size();

    if (pre_cas_hook_) {
      pre_cas_hook_(record.key, record.index, new_index);
    }

    // Atomic re-validation under the LSM lock closes the race window between
    // the comparison above and the write-back. On conflict we deliberately
    // do not install new_index: installing it would resurrect the old value.
    const CasBlobResult cas =
        lsm_->CompareAndSwapBlobIndex(record.key, record.index, new_index);
    if (cas == CasBlobResult::kSwapped) {
      ++report->cas_succeeded;
    } else {
      ++report->cas_conflicts;
    }
    return true;
  });

  if (!scan_status.ok()) {
    report->status = scan_status;
    return;
  }
  if (!report->status.ok()) {
    return;
  }

  // Every record in this file has now been resolved: either its pointer was
  // relocated via a successful CAS, or a concurrent mutation already moved the
  // key away. No LSM entry references this file anymore.
  stats_->RemoveFile(file_number);
  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    processed_files_.insert(file_number);
  }
}

void GcEngine::RunCleanup(GcRunReport* report) {
  std::vector<uint64_t> pending;
  {
    std::lock_guard<std::mutex> state_lock(state_mutex_);
    pending.assign(processed_files_.begin(), processed_files_.end());
  }

  for (uint64_t file_number : pending) {
    std::unique_lock<std::shared_mutex> read_gate;
    if (read_gate_ != nullptr) {
      read_gate = std::unique_lock<std::shared_mutex>(*read_gate_);
    }
    Status deletion_status;
    deletion_status = snapshots_->DeleteFileIfUnpinned(
        file_number, [this, file_number]() {
          return blobs_->DeleteFile(file_number, nullptr);
        });

    if (deletion_status.ok()) {
      report->deleted_files.push_back(file_number);
      std::lock_guard<std::mutex> state_lock(state_mutex_);
      processed_files_.erase(file_number);
    } else if (deletion_status.code() == StatusCode::Busy) {
      report->deferred_files.push_back(file_number);
    } else {
      report->status = deletion_status;
      return;
    }
  }
}

std::size_t GcEngine::PendingCleanupCount() const {
  std::lock_guard<std::mutex> state_lock(state_mutex_);
  return processed_files_.size();
}

}  // namespace titan
