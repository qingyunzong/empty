#include "mini_blobdb/blobdb.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace mini_blobdb {

struct KVEngine::Impl {
  struct Version {
    std::uint64_t seq = 0;
    BlobIndex index;
  };

  // key -> all committed versions, ascending by sequence number.
  std::map<std::string, std::vector<Version>> versions;
  std::uint64_t last_sequence = 0;
  bool fail_next_compaction = false;
  std::unique_ptr<Clock> owned_clock;

  // Finds the newest version whose sequence is <= snapshot_seq. A null
  // snapshot selects the latest version.
  const Version* FindVisible(const std::string& key,
                             const Snapshot* snapshot) const {
    auto it = versions.find(key);
    if (it == versions.end() || it->second.empty()) {
      return nullptr;
    }
    const std::vector<Version>& chain = it->second;
    if (snapshot == nullptr) {
      return &chain.back();
    }
    const std::uint64_t limit = snapshot->seq();
    auto visible = std::upper_bound(
        chain.begin(), chain.end(), limit,
        [](std::uint64_t value, const Version& version) {
          return value < version.seq;
        });
    if (visible == chain.begin()) {
      return nullptr;
    }
    --visible;
    return &(*visible);
  }

  bool FileReferenced(std::uint64_t file_number,
                      const std::vector<std::uint64_t>& snapshot_seqs) const {
    for (const auto& pair : versions) {
      const auto& chain = pair.second;
      for (std::size_t i = 0; i < chain.size(); ++i) {
        const Version& version = chain[i];
        if (!version.index.IsExternal() ||
            version.index.blob_file_number != file_number) {
          continue;
        }
        // The latest version always needs its backing record.
        if (i + 1 == chain.size()) {
          return true;
        }
        // Retain the file if any live snapshot can resolve this version.
        const std::uint64_t next_seq = chain[i + 1].seq;
        for (std::uint64_t snapshot_seq : snapshot_seqs) {
          if (version.seq <= snapshot_seq && next_seq > snapshot_seq) {
            return true;
          }
        }
      }
    }
    return false;
  }
};

KVEngine::KVEngine()
    : impl_(std::make_unique<Impl>()),
      blob_db_(std::make_unique<BlobDB>()) {}

KVEngine::~KVEngine() {
  Close();
}

Status KVEngine::Open(const std::string& path,
                      const BlobDBOptions& options) {
  return Open(path, options, nullptr);
}

Status KVEngine::Open(const std::string& path,
                      const BlobDBOptions& options,
                      std::unique_ptr<Clock> clock) {
  static SystemClock default_clock;
  impl_->owned_clock = std::move(clock);
  const Clock* clock_ptr =
      impl_->owned_clock != nullptr
          ? static_cast<const Clock*>(impl_->owned_clock.get())
          : static_cast<const Clock*>(&default_clock);
  return blob_db_->Open(path, options, this, clock_ptr);
}

Status KVEngine::Close() {
  return blob_db_->Close();
}

Status KVEngine::Put(const std::string& key, const std::string& value,
                     std::uint64_t ttl_ms) {
  if (key.empty()) {
    return Status::InvalidArgument("key must not be empty");
  }
  const std::uint64_t now = blob_db_->NowMillis();
  const std::uint64_t expiration =
      ttl_ms == 0 ? 0 : now + ttl_ms;

  BlobIndex index;
  if (value.size() > blob_db_->options().min_blob_size) {
    Status status =
        blob_db_->WriteBlobRecord(key, value, expiration, &index);
    if (!status.ok()) {
      return status;
    }
  } else if (expiration != 0) {
    index = BlobIndex::MakeInlineTTL(value, expiration);
  } else {
    index = BlobIndex::MakeInline(value);
  }

  ++impl_->last_sequence;
  impl_->versions[key].push_back(
      Impl::Version{impl_->last_sequence, std::move(index)});
  return Status::Ok();
}

Status KVEngine::Delete(const std::string& key, std::uint64_t ttl_ms) {
  if (key.empty()) {
    return Status::InvalidArgument("key must not be empty");
  }
  const std::uint64_t now = blob_db_->NowMillis();
  const std::uint64_t expiration = ttl_ms == 0 ? 0 : now + ttl_ms;
  ++impl_->last_sequence;
  impl_->versions[key].push_back(
      Impl::Version{impl_->last_sequence,
                    BlobIndex::MakeDeletion(expiration)});
  return Status::Ok();
}

Status KVEngine::GetIndex(const std::string& key, KVReadResult* result,
                         const Snapshot* snapshot) {
  result->found = false;
  const Impl::Version* version = impl_->FindVisible(key, snapshot);
  if (version == nullptr) {
    return Status::NotFound("key not visible");
  }
  if (version->index.type == BlobIndexType::kDeletion) {
    if (version->index.IsExpired(blob_db_->NowMillis())) {
      return Status::NotFound("key not visible");
    }
    return Status::NotFound("key deleted");
  }
  if (version->index.IsExpired(blob_db_->NowMillis())) {
    return Status::NotFound("key expired");
  }
  result->index = version->index;
  result->found = true;
  return Status::Ok();
}

Status KVEngine::Get(const std::string& key, std::string* value,
                     const Snapshot* snapshot) {
  KVReadResult result;
  Status status = GetIndex(key, &result, snapshot);
  if (!status.ok()) {
    return status;
  }
  if (result.index.IsExternal()) {
    bool expired = false;
    status = blob_db_->ReadBlobRecord(result.index, value, &expired);
    if (!status.ok()) {
      return status;
    }
    if (expired) {
      return Status::NotFound("key expired");
    }
    return Status::Ok();
  }
  *value = result.index.inline_value;
  return Status::Ok();
}

Snapshot KVEngine::GetSnapshot() {
  return Snapshot(impl_->last_sequence, blob_db_.get());
}

std::uint64_t KVEngine::LastSequence() const {
  return impl_->last_sequence;
}

void KVEngine::SetFailNextCompaction(bool fail) {
  impl_->fail_next_compaction = fail;
}

Status KVEngine::Compact() {
  const std::vector<std::uint64_t> snapshot_seqs =
      blob_db_->LiveSnapshotSeqs();
  const std::uint64_t now = blob_db_->NowMillis();

  // Build the compacted map first; only swap it in after the garbage ledger
  // commits successfully, giving all-or-nothing compaction semantics.
  std::map<std::string, std::vector<Impl::Version>> compacted;
  std::map<std::uint64_t, GarbageStats> deltas;

  for (const auto& pair : impl_->versions) {
    const std::vector<Impl::Version>& chain = pair.second;
    std::vector<Impl::Version> retained;
    for (std::size_t i = 0; i < chain.size(); ++i) {
      const Impl::Version& version = chain[i];
      const bool is_latest = (i + 1 == chain.size());
      bool visible_to_snapshot = false;
      if (!is_latest) {
        const std::uint64_t next_seq = chain[i + 1].seq;
        for (std::uint64_t snapshot_seq : snapshot_seqs) {
          if (version.seq <= snapshot_seq && next_seq > snapshot_seq) {
            visible_to_snapshot = true;
            break;
          }
        }
      }

      if (!is_latest && !visible_to_snapshot) {
        // Superseded and beyond every live snapshot: drop from the map.
      } else if (version.index.IsExpired(now)) {
        // Expired entries are eliminated, including the newest version.
      } else {
        // Still needed (newest live version or snapshot-visible): retain.
        retained.push_back(version);
      }

      // Every superseded (non-latest) external version is file-level garbage,
      // including ones retained for snapshot reads: their bytes are dead in
      // the current tree, and the pinner keeps the physical file alive until
      // the referencing snapshot is released. An expired latest version is
      // likewise garbage.
      const bool is_garbage =
          version.index.IsExternal() &&
          (!is_latest || version.index.IsExpired(now));
      if (is_garbage) {
        auto& stats = deltas[version.index.blob_file_number];
        stats.garbage_count += 1;
        stats.garbage_bytes += version.index.size;
      }
    }

    // Drop fully obsolete key chains (expired tombstones have no readers).
    if (!retained.empty()) {
      compacted.emplace(pair.first, std::move(retained));
    }
  }

  if (impl_->fail_next_compaction) {
    impl_->fail_next_compaction = false;
    return Status::Aborted(
        "simulated compaction failure: garbage ledger untouched");
  }

  if (!deltas.empty()) {
    blob_db_->BeginGarbageTransaction();
    for (const auto& delta : deltas) {
      blob_db_->AddGarbage(delta.first, delta.second.garbage_count,
                           delta.second.garbage_bytes);
    }
    Status commit_status = blob_db_->CommitGarbage();
    if (!commit_status.ok()) {
      blob_db_->RollbackGarbage();
      return commit_status;
    }
  }
  impl_->versions = std::move(compacted);

  if (blob_db_->options().enable_garbage_collection) {
    Status gc_status = RunGarbageCollection();
    if (!gc_status.ok()) {
      return gc_status;
    }
  }
  return Status::Ok();
}

Status KVEngine::RunGarbageCollection() {
  std::vector<std::uint64_t> candidates = blob_db_->PickGCCandidates();
  const std::vector<std::uint64_t> snapshot_seqs =
      blob_db_->LiveSnapshotSeqs();
  for (std::uint64_t file_number : candidates) {
    Status status = blob_db_->RewriteBlobFile(
        file_number,
        [&](const BlobRecord& old_record,
            const BlobIndex& new_index) {
          auto it = impl_->versions.find(old_record.key);
          if (it == impl_->versions.end()) {
            // No LSM pointer references this record anymore; nothing to move.
            return Status::Ok();
          }
          for (Impl::Version& version : it->second) {
            // Never rewrite a version that any live snapshot can resolve.
            bool snapshot_visible = false;
            for (std::uint64_t snapshot_seq : snapshot_seqs) {
              if (version.seq <= snapshot_seq) {
                snapshot_visible = true;
                break;
              }
            }
            if (snapshot_visible) {
              continue;
            }
            if (version.index.IsExternal() &&
                version.index.blob_file_number == file_number &&
                version.index.offset == old_record.offset) {
              version.index = new_index;
            }
          }
          return Status::Ok();
        });
    if (!status.ok() && !status.IsNotFound()) {
      return status;
    }
  }
  return Status::Ok();
}

bool KVEngine::IsBlobFilePinned(std::uint64_t blob_file_number) const {
  const std::vector<std::uint64_t> snapshot_seqs =
      blob_db_->LiveSnapshotSeqs();
  if (snapshot_seqs.empty()) {
    return false;
  }
  return impl_->FileReferenced(blob_file_number, snapshot_seqs);
}

std::size_t KVEngine::VersionCount() const {
  std::size_t total = 0;
  for (const auto& pair : impl_->versions) {
    total += pair.second.size();
  }
  return total;
}

std::size_t KVEngine::KeyCount() const {
  return impl_->versions.size();
}

}  // namespace mini_blobdb
