#include "titan/lsm_store.h"

namespace titan {

void LsmStore::RecordObsoleteLocked(const std::string& key) {
  auto it = entries_.find(key);
  if (it == entries_.end() || it->second.deleted ||
      it->second.encoded.empty()) {
    return;
  }
  bool is_blob = false;
  std::string inline_value;
  BlobIndex old_index;
  Status status = DecodeLsmValue(it->second.encoded, &is_blob, &inline_value,
                                 &old_index);
  if (status.ok() && is_blob) {
    obsolete_indexes_.push_back(old_index);
  }
}

void LsmStore::Put(std::string key, std::string encoded_value) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++sequence_;
  RecordObsoleteLocked(key);
  LsmEntry entry;
  entry.sequence = sequence_;
  entry.deleted = false;
  entry.encoded = std::move(encoded_value);
  entries_[key] = std::move(entry);
}

bool LsmStore::Delete(std::string key) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = entries_.find(key);
  const bool was_live =
      it != entries_.end() && !it->second.deleted;
  if (was_live) {
    RecordObsoleteLocked(key);
  }
  ++sequence_;
  LsmEntry tombstone;
  tombstone.sequence = sequence_;
  tombstone.deleted = true;
  entries_[key] = std::move(tombstone);
  return was_live;
}

bool LsmStore::Get(const std::string& key, LsmEntry* out) const {
  if (out == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = entries_.find(key);
  if (it == entries_.end()) {
    return false;
  }
  *out = it->second;
  return true;
}

CasBlobResult LsmStore::CompareAndSwapBlobIndex(const std::string& key,
                                                const BlobIndex& expected,
                                                const BlobIndex& desired) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = entries_.find(key);
  if (it == entries_.end()) {
    return CasBlobResult::kNotFound;
  }
  LsmEntry& entry = it->second;
  if (entry.deleted || entry.encoded.empty()) {
    return CasBlobResult::kMismatch;
  }
  bool is_blob = false;
  std::string inline_value;
  BlobIndex current;
  Status status =
      DecodeLsmValue(entry.encoded, &is_blob, &inline_value, &current);
  if (!status.ok() || !is_blob || current != expected) {
    return CasBlobResult::kMismatch;
  }
  entry.encoded = EncodeBlobValue(desired);
  return CasBlobResult::kSwapped;
}

std::vector<BlobIndex> LsmStore::DrainObsoleteIndexes() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<BlobIndex> drained;
  drained.swap(obsolete_indexes_);
  return drained;
}

std::vector<std::pair<std::string, LsmEntry>> LsmStore::Entries() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::pair<std::string, LsmEntry>> snapshot;
  snapshot.reserve(entries_.size());
  for (const auto& entry : entries_) {
    snapshot.emplace_back(entry.first, entry.second);
  }
  return snapshot;
}

std::size_t LsmStore::KeyCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.size();
}

uint64_t LsmStore::LatestSequence() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sequence_;
}

}  // namespace titan
