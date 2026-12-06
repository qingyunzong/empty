#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

#include "titan/blob_index.h"

namespace titan {

// One latest LSM version per key. `encoded` is the LSM-framed value produced
// by EncodeInlineValue / EncodeBlobValue. Tombstones use deleted=true with an
// empty encoded payload.
struct LsmEntry {
  uint64_t sequence = 0;
  bool deleted = false;
  std::string encoded;
};

enum class CasBlobResult {
  kSwapped,      // Current pointer matched expected; write-back installed.
  kMismatch,     // Key exists but points elsewhere / is inline / deleted.
  kNotFound      // Key has no entry.
};

// Minimal thread-safe LSM-style key store used as the upper layer. It keeps the
// latest version of each key and records every superseded BlobIndex so that a
// simulated LSM Compaction can report discardable bytes to the tracker.
class LsmStore {
 public:
  LsmStore() = default;
  LsmStore(const LsmStore&) = delete;
  LsmStore& operator=(const LsmStore&) = delete;

  void Put(std::string key, std::string encoded_value);

  // Inserts a tombstone. Returns true if a live entry was removed.
  bool Delete(const std::string key);

  // Copies the latest entry. Returns false when the key has never been seen.
  bool Get(const std::string& key, LsmEntry* out) const;

  // Optimistic Write-Back compare-and-swap for GC relocation. The encoded
  // value of `key` is replaced with EncodeBlobValue(desired) only when its
  // current BlobIndex is exactly `expected`. The version sequence is preserved
  // because relocation does not create a new logical user version.
  CasBlobResult CompareAndSwapBlobIndex(const std::string& key,
                                        const BlobIndex& expected,
                                        const BlobIndex& desired);

  // Returns and clears BlobIndexes of versions invalidated by Put/Delete since
  // the last drain. A Compaction pass feeds these to the discard tracker.
  std::vector<BlobIndex> DrainObsoleteIndexes();

  // Snapshot copy of every entry (safe to use without holding internal locks).
  std::vector<std::pair<std::string, LsmEntry>> Entries() const;

  std::size_t KeyCount() const;
  uint64_t LatestSequence() const;

 private:
  void RecordObsoleteLocked(const std::string& key);

  mutable std::mutex mutex_;
  std::unordered_map<std::string, LsmEntry> entries_;
  std::vector<BlobIndex> obsolete_indexes_;
  uint64_t sequence_ = 0;
};

}  // namespace titan
