#pragma once

#include "ttlstore/clock.hpp"
#include "ttlstore/types.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ttlstore {

enum class FailPoint : std::uint8_t {
  None = 0,
  SegmentTempWritten = 1,
  SegmentRenamed = 2,
  BeforeManifestCommit = 3,
  AfterManifestCommit = 4,
  BeforeArtifactRemoval = 5,
  BeforeWalCheckpoint = 6,
  AfterWalCheckpoint = 7,
};

using FailPointHook = std::function<void(FailPoint)>;

struct Options {
  std::shared_ptr<Clock> clock = SystemClock::instance();

  std::size_t active_segment_max_entries = 4096;
  std::size_t max_merge_entries = 65536;
  std::size_t min_merge_segments = 2;
  Timestamp merge_window_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::seconds(30)).count();
  Timestamp cold_after_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::seconds(300)).count();
  Timestamp default_ttl_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::hours(1)).count();

  // When set, the store keeps an atomic on-disk manifest, segment files and a
  // write-ahead log in this directory.
  std::optional<std::filesystem::path> directory;
  bool sync_writes = false;

  // Reclaiming the memory of a dropped segment is deliberately decoupled from
  // the metadata cut-over so that bulk eviction stays O(number of segments).
  bool async_reclaim = true;

  // Optional periodic maintenance (0 disables the thread).
  std::chrono::nanoseconds maintenance_interval{0};

  FailPointHook failpoint;
};

class Store {
 public:
  explicit Store(Options options = {});
  ~Store();

  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;
  Store(Store&&) = delete;
  Store& operator=(Store&&) = delete;

  WriteResult put(std::string key, std::string value);
  WriteResult put(std::string key, std::string value, std::chrono::nanoseconds ttl);
  WriteResult put_until(std::string key, std::string value, Timestamp expire_at);
  WriteResult put_at(std::string key, std::string value, Timestamp timestamp,
                     Timestamp expire_at);

  [[nodiscard]] std::optional<EntryView> get(std::string_view key) const;
  [[nodiscard]] std::optional<EntryView> get_at(std::string_view key, Timestamp now) const;
  [[nodiscard]] std::vector<EntryView> scan(const ScanOptions& options = {}) const;
  [[nodiscard]] std::vector<EntryView> scan_at(const ScanOptions& options, Timestamp now) const;

  // Atomically move all fully expired segments (including a fully expired
  // active segment) into the tombstone set. Tombstones are retained exactly as
  // long as an older live version could otherwise become visible again.
  PurgeReport purge_expired(Timestamp now);
  PurgeReport purge_expired();

  // Merge adjacent sealed segments whose timestamp spans fit one window.
  MergeReport merge_segments(bool force = false);
  MergeReport merge_segments(Timestamp now, bool force);

  // Atomically reclassify old hot segments as cold without copying their data.
  MigrateReport migrate_cold(Timestamp now);
  MigrateReport migrate_cold();

  MaintenanceReport maintain();
  MaintenanceReport maintain(Timestamp now);

  // Force the mutable active segment into an immutable, persisted segment.
  void flush();

  [[nodiscard]] SegmentSnapshot snapshot() const;
  [[nodiscard]] std::uint64_t generation() const;
  [[nodiscard]] Sequence last_sequence() const;
  [[nodiscard]] std::size_t pending_reclaim() const;

  // Invariants used by tests: every published segment has exact min/max
  // timestamp and sequence bounds, unique ids, and no empty live segment.
  [[nodiscard]] bool verify() const;

  // Reclaim retired snapshots synchronously. Normally done by the background
  // reclaimer; exposed for deterministic tests and shutdown.
  void reclaim_now();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace ttlstore
