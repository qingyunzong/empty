#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace hrelog {

// Configuration for a durable, erasure-coded append log.
//
// The log stripes the logical byte stream over `data_shards` data files plus
// one XOR parity file.  Any single data or parity file may be deleted or
// corrupted without losing committed records.
struct Options {
  std::filesystem::path directory;

  // Number of data shards.  The log uses data_shards + 1 files.
  std::uint32_t data_shards = 8;

  // Maximum bytes per shard in one stripe.  A flushed segment can contain up
  // to data_shards * stripe_bytes logical bytes.
  std::uint32_t stripe_bytes = 1u << 20;

  // fdatasync shard files and replicated commit metadata during Sync().
  bool fsync = true;

  // If true, every Append() is committed before it returns.  The default is
  // group/batched commit: call Sync() (or AppendAndSync) for durability.
  bool sync_on_append = false;

  // Re-check shard file identity/mtime/size before reads.  This lets a read
  // notice a shard deleted or modified while the log is open and repair it.
  bool verify_on_read = true;

  // Upper bound for the decoded-segment cache.  Set to zero to disable it.
  std::size_t segment_cache_bytes = 64u << 20;
};

class CorruptionError : public std::runtime_error {
 public:
  explicit CorruptionError(const std::string& what)
      : std::runtime_error(what) {}
};

// A thread-safe append-only log.
//
// Append() returns the byte offset of the record in the concatenated payload
// stream.  Read(offset, length) returns bytes from that stream.  Offsets are
// stable across reopen and recovery.  A record is committed once Sync() (or
// AppendAndSync()) succeeds; records accepted only into the in-memory tail are
// discarded after a process crash.
class Log {
 public:
  explicit Log(const Options& options);
  ~Log();

  Log(const Log&) = delete;
  Log& operator=(const Log&) = delete;
  Log(Log&&) = delete;
  Log& operator=(Log&&) = delete;

  // Appends one record.  Returns the payload byte offset of the record.
  std::uint64_t Append(std::span<const std::byte> payload);
  std::uint64_t Append(std::string_view payload);

  // Appends and commits in one call.
  std::uint64_t AppendAndSync(std::span<const std::byte> payload);
  std::uint64_t AppendAndSync(std::string_view payload);

  // Flushes the in-memory tail and makes every appended record durable.
  void Sync();

  // Reads up to `length` bytes of concatenated record payloads starting at
  // `offset`.  If `offset` is at the end of the log, returns an empty vector.
  // Throws std::out_of_range when offset > Size().
  std::vector<std::byte> Read(std::uint64_t offset, std::size_t length);

  // Returns the payload of the record whose payload starts exactly at
  // `offset`.  Throws std::out_of_range if no record starts there.
  std::vector<std::byte> ReadRecord(std::uint64_t offset);

  // Total appended payload bytes, including records not yet committed.
  std::uint64_t Size() const;

  // Payload bytes covered by the last successful Sync().
  std::uint64_t CommittedSize() const;

  std::uint64_t RecordCount() const;
  std::uint32_t DataShards() const;
  std::uint32_t StripeBytes() const;

 private:
  struct Impl;
  Impl* impl_;
};

}  // namespace hrelog
