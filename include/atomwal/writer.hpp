#pragma once

#include "record.hpp"
#include "storage.hpp"

#include <cstdint>
#include <vector>

namespace atomwal {

// Append-only WriteBatch WAL writer.
//
// Each batch is encoded into one contiguous record (header segment + payload
// segment with dual CRC) and handed to the storage as a single append. The
// record is fully self-describing, so a record spanning many physical blocks
// needs no block padding or sector assumptions: recovery validates the whole
// record before replaying it.
//
// With sync_each_batch=true (default) every completed batch is fsync'ed before
// append_batch returns, giving the strict all-or-nothing restart contract.
class WalWriter {
public:
  WalWriter(ILogStorage& storage, std::uint64_t next_batch_id = 1,
            bool sync_each_batch = true)
      : storage_(storage), next_batch_id_(next_batch_id),
        sync_each_batch_(sync_each_batch) {}

  // Frame and persist one batch. On success *assigned_id (if non-null) is the
  // monotonic batch id stored in the header. A failure leaves at most a torn
  // prefix on the media, which recovery truncates.
  Status append_batch(const WriteBatch& batch, std::uint64_t* assigned_id = nullptr) {
    if (batch.empty()) {
      return Status::failure(WalError::InvalidArgument, "refusing to append empty batch");
    }
    const std::uint64_t batch_id = next_batch_id_;
    std::vector<std::uint8_t> record;
    Status built = build_record(batch_id, batch, record);
    if (!built.ok()) {
      return built;
    }

    Status written = storage_.append(record.data(), record.size());
    if (!written.ok()) {
      return written;
    }
    bytes_appended_ += static_cast<std::uint64_t>(record.size());

    if (sync_each_batch_) {
      Status synced = storage_.sync();
      if (!synced.ok()) {
        return synced;
      }
    }

    ++next_batch_id_;
    if (assigned_id != nullptr) {
      *assigned_id = batch_id;
    }
    return Status::success();
  }

  Status sync() { return storage_.sync(); }

  [[nodiscard]] std::uint64_t next_batch_id() const noexcept { return next_batch_id_; }
  [[nodiscard]] std::uint64_t bytes_appended() const noexcept { return bytes_appended_; }
  [[nodiscard]] ILogStorage& storage() noexcept { return storage_; }

  // After recovery, continue appending with the id following the last intact
  // batch (RecoveryReport::last_batch_id + 1).
  void set_next_batch_id(std::uint64_t id) noexcept { next_batch_id_ = id; }

private:
  ILogStorage& storage_;
  std::uint64_t next_batch_id_;
  bool sync_each_batch_;
  std::uint64_t bytes_appended_ = 0;
};

}  // namespace atomwal
