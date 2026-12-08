#pragma once

#include "record.hpp"
#include "sink.hpp"
#include "storage.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace atomwal {

struct RecoveryOptions {
  // When true (default), the first invalid/torn record and every byte after
  // it are physically removed from the log, truncating at the exact start
  // offset of the bad record - which is precisely the end boundary of the
  // last fully intact batch.
  bool strict_truncate = true;

  // fsync the storage after the truncation so the rollback itself is durable.
  bool sync_after_truncate = true;

  // Reject records whose declared payload exceeds this bound.
  std::uint64_t max_payload_bytes = WriteBatch::kDefaultMaxPayloadBytes;
};

struct RecoveryReport {
  // Status of storage IO during the scan/truncate. Non-ok means recovery did
  // not complete and the caller must retry or surface the IO failure.
  Status io_status = Status::success();

  // True when the scan reached EOF without encountering any invalid record.
  bool clean_eof = false;

  // True when a corrupt/torn tail was found.
  bool corruption_detected = false;
  WalError corruption = WalError::Ok;
  std::string corruption_detail;

  // Byte offset of the first bad record (the truncation target). Equals the
  // end offset of the last intact batch, or 0 when even the first record is
  // damaged.
  std::uint64_t bad_record_offset = std::numeric_limits<std::uint64_t>::max();
  std::uint64_t last_good_offset = 0;

  bool truncated = false;
  std::uint64_t truncated_bytes = 0;

  // Replay accounting (only complete, validated batches are replayed).
  std::uint64_t batches_replayed = 0;
  std::uint64_t entries_replayed = 0;
  std::uint64_t last_batch_id = 0;

  // Set if the state machine sink rejected a fully valid batch.
  bool sink_failed = false;
};

namespace recovery_detail {

struct ScannedBatch {
  std::uint64_t offset = 0;
  BatchHeader header;
  WriteBatch batch;
};

inline RecoveryReport fail_corruption(RecoveryReport& report, std::uint64_t bad_offset,
                                     WalError code, std::string detail = {}) {
  report.corruption_detected = true;
  report.corruption = code;
  report.corruption_detail = std::move(detail);
  report.bad_record_offset = bad_offset;
  return report;
}

}  // namespace recovery_detail

// Strict WAL recovery kernel.
//
// Scan contract (sequential, from offset 0):
//   1. Read the fixed 40-byte header. A short read means a torn header at the
//      tail -> the record starting at `pos` is incomplete.
//   2. Validate magic/version/header length/flags and the header-segment CRC.
//      Any failure means the metadata at `pos` is untrustworthy.
//   3. Check declared payload_len against the configured limit and the media
//      size (overflow/tear guard), then read the payload segment.
//   4. Verify the payload-segment CRC32C.
//   5. Strictly decode exactly entry_count entries consuming the whole payload.
// A record passing all five stages is the only unit that may be replayed.
//
// On the first failure the scan stops at `pos` (= end of the previous intact
// record). With strict_truncate the media is truncated to `pos` and synced,
// i.e. the log is rolled back to the last good batch boundary. All validated
// batches are collected first; truncation is persisted before any replay, so a
// crash during recovery cannot expose a half batch. Replay then feeds whole
// batches to the sink in order.
[[nodiscard]] inline RecoveryReport recover_log(ILogStorage& storage, BatchSink& sink,
                                               const RecoveryOptions& options = {}) {
  using recovery_detail::ScannedBatch;
  RecoveryReport report;

  std::vector<ScannedBatch> good_batches;
  std::uint64_t pos = 0;
  const std::uint64_t media_size = storage.size();

  while (pos < media_size) {
    std::uint8_t raw_header[kHeaderSize] = {};
    Status header_read = storage.read_at(pos, raw_header, kHeaderSize);
    if (!header_read.ok()) {
      if (header_read.code == WalError::ShortRead) {
        recovery_detail::fail_corruption(report, pos, WalError::TruncatedRecord,
                                         "partial record header at tail");
      } else {
        report.io_status = std::move(header_read);
        return report;
      }
      break;
    }

    BatchHeader header;
    WalError header_error = validate_header_bytes(raw_header, header);
    if (header_error != WalError::Ok) {
      recovery_detail::fail_corruption(report, pos, header_error,
                                       std::string(wal_error_message(header_error)));
      break;
    }

    const std::uint64_t payload_offset = pos + kHeaderSize;
    if (header.payload_len > options.max_payload_bytes) {
      recovery_detail::fail_corruption(report, pos, WalError::PayloadTooLarge,
                                        "declared payload length exceeds limit");
      break;
    }
    if (header.payload_len > media_size - payload_offset) {
      recovery_detail::fail_corruption(report, pos, WalError::TruncatedRecord,
                                       "payload extends past end of log");
      break;
    }

    std::vector<std::uint8_t> payload(static_cast<std::size_t>(header.payload_len));
    Status payload_read =
        storage.read_at(payload_offset, payload.data(), payload.size());
    if (!payload_read.ok()) {
      if (payload_read.code == WalError::ShortRead) {
        recovery_detail::fail_corruption(report, pos, WalError::TruncatedRecord,
                                         "partial payload at tail");
      } else {
        report.io_status = std::move(payload_read);
        return report;
      }
      break;
    }

    const std::uint32_t actual_payload_crc = crc32c(payload);
    if (actual_payload_crc != header.payload_crc) {
      recovery_detail::fail_corruption(report, pos, WalError::PayloadCrcMismatch,
                                       "payload segment checksum mismatch");
      break;
    }

    WriteBatch batch;
    WalError decode_error = WalError::Ok;
    if (!WriteBatch::decode_payload(payload.data(), payload.size(),
                                   header.entry_count, batch, &decode_error)) {
      recovery_detail::fail_corruption(report, pos, decode_error,
                                       std::string(wal_error_message(decode_error)));
      break;
    }

    good_batches.push_back(ScannedBatch{pos, header, std::move(batch)});
    pos = payload_offset + header.payload_len;
  }

  report.last_good_offset = pos;
  report.batches_replayed = static_cast<std::uint64_t>(good_batches.size());

  if (!report.corruption_detected && pos == media_size) {
    report.clean_eof = true;
  }

  // Persist the strict rollback before replaying anything.
  if (report.corruption_detected && options.strict_truncate) {
    if (pos < media_size) {
      Status truncate_status = storage.truncate(pos);
      if (!truncate_status.ok()) {
        report.io_status = std::move(truncate_status);
        return report;
      }
      report.truncated = true;
      report.truncated_bytes = media_size - pos;
      if (options.sync_after_truncate) {
        Status sync_status = storage.sync();
        if (!sync_status.ok()) {
          report.io_status = std::move(sync_status);
          return report;
        }
      }
    }
  }

  // Replay whole validated batches only.
  std::uint64_t replayed = 0;
  std::uint64_t entries = 0;
  std::uint64_t last_replayed_id = 0;
  for (const ScannedBatch& scanned : good_batches) {
    if (!sink.apply_batch(scanned.header.batch_id, scanned.batch)) {
      report.sink_failed = true;
      report.batches_replayed = replayed;
      report.entries_replayed = entries;
      report.last_batch_id = last_replayed_id;
      return report;
    }
    ++replayed;
    entries += scanned.batch.entry_count();
    last_replayed_id = scanned.header.batch_id;
  }
  report.batches_replayed = replayed;
  report.entries_replayed = entries;
  report.last_batch_id = last_replayed_id;

  report.io_status = Status::success();
  return report;
}

// Convenience wrapper for a POSIX file-backed WAL.
[[nodiscard]] inline RecoveryReport recover_file(const std::string& path, BatchSink& sink,
                                                 const RecoveryOptions& options = {}) {
  PosixFileStorage storage;
  Status open_status = PosixFileStorage::open(path, storage, /*create=*/false);
  if (!open_status.ok()) {
    RecoveryReport report;
    report.io_status = std::move(open_status);
    return report;
  }
  return recover_log(storage, sink, options);
}

}  // namespace atomwal
