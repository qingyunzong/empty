// SPDX-License-Identifier: MIT
// Embeddable transactional write-batch index (RocksDB WriteBatchWithIndex style).
// Zero external dependencies, C++17.
#ifndef WBWI_WRITE_BATCH_WITH_INDEX_H
#define WBWI_WRITE_BATCH_WITH_INDEX_H

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace wbwi {

// Operation tags stored inside the serialized write batch.
enum class ValueType : uint8_t {
  kDeletion = 0x0,
  kValue = 0x1,
  kMerge = 0x2,
  kSingleDeletion = 0x3,
};

// Result status. Mirrors the small subset of rocksdb::Status semantics that
// this library needs.
enum class StatusCode {
  kOk,
  kNotFound,
  kMergeInProgress,
  kInvalidArgument,
  kCorruption,
};

class Status {
 public:
  Status() = default;
  Status(StatusCode code, std::string message)
      : code_(code), message_(std::move(message)) {}

  static Status OK() { return Status(); }
  static Status NotFound(std::string msg = "") {
    return Status(StatusCode::kNotFound, std::move(msg));
  }
  static Status MergeInProgress(std::string msg = "") {
    return Status(StatusCode::kMergeInProgress, std::move(msg));
  }
  static Status InvalidArgument(std::string msg) {
    return Status(StatusCode::kInvalidArgument, std::move(msg));
  }
  static Status Corruption(std::string msg) {
    return Status(StatusCode::kCorruption, std::move(msg));
  }

  bool ok() const { return code_ == StatusCode::kOk; }
  bool IsNotFound() const { return code_ == StatusCode::kNotFound; }
  bool IsMergeInProgress() const {
    return code_ == StatusCode::kMergeInProgress;
  }
  bool IsInvalidArgument() const {
    return code_ == StatusCode::kInvalidArgument;
  }
  bool IsCorruption() const { return code_ == StatusCode::kCorruption; }
  StatusCode code() const { return code_; }
  const std::string& message() const { return message_; }

 private:
  StatusCode code_ = StatusCode::kOk;
  std::string message_;
};

// User supplied merge operator: folds an ordered chain of merge operands onto
// a base value. When no base value exists (key absent in the baseline and the
// batch only contains Merge entries) existing_base is false.
class MergeOperator {
 public:
 virtual ~MergeOperator() = default;
  virtual const char* Name() const = 0;
  // Returns false (and sets *error) if the operand chain cannot be folded.
  virtual bool FullMergeV2(std::string_view existing_value, bool existing_base,
                           const std::string_view* operands,
                           size_t num_operands, std::string* result,
                           std::string* error) const = 0;
};

// Built-in merge operators -------------------------------------------------

// Concatenates every operand onto the base value (list append semantics).
const MergeOperator* StringAppendOperator();

// Treats base value and every operand as big-endian? No: little-endian uint64
// decimal ASCII ("123"), sums them. Missing base is treated as zero.
const MergeOperator* UInt64AddOperator();

// Bidirectional iterator over an ordered key/value source.
class Iterator {
 public:
  virtual ~Iterator() = default;
  virtual bool Valid() const = 0;
  virtual void Seek(std::string_view target) = 0;
  virtual void SeekForPrev(std::string_view target) = 0;
  virtual void SeekToFirst() = 0;
  virtual void SeekToLast() = 0;
  virtual void Next() = 0;
  virtual void Prev() = 0;
  virtual std::string_view key() const = 0;
  virtual std::string_view value() const = 0;
  virtual Status status() const { return Status::OK(); }
};

// Ordered baseline snapshot (e.g. an in-memory map or a DB snapshot wrapper).
class KeyValueStore {
 public:
  virtual ~KeyValueStore() = default;
  // Return NotFound when the key does not exist.
  virtual Status Get(std::string_view key, std::string* value) const = 0;
  // The returned iterator is owned by the caller.
  virtual std::unique_ptr<Iterator> NewIterator() const = 0;
};

// WriteBatchWithIndex -------------------------------------------------------
//
// Buffers Put/Delete/SingleDelete/Merge records in an append-only serialized
// byte buffer while maintaining an in-memory ordered index (red-black tree)
// keyed by user key. Each index entry remembers the full per-key operation
// history so that nested save points can be rolled back exactly.
namespace detail {
struct Impl;
}  // namespace detail

class WriteBatchWithIndex {
 public:
  // overwrite_key == true  : only the newest operation per key is visible
  //                          (Merge entries still fold onto a preceding Put).
  // overwrite_key == false : the complete per-key history is retained so that
  //                          chains of consecutive Merge operands stack.
  explicit WriteBatchWithIndex(const MergeOperator* merge_operator = nullptr,
                               bool overwrite_key = false);
  ~WriteBatchWithIndex();

  WriteBatchWithIndex(const WriteBatchWithIndex&) = delete;
  WriteBatchWithIndex& operator=(const WriteBatchWithIndex&) = delete;
  WriteBatchWithIndex(WriteBatchWithIndex&&) noexcept;
  WriteBatchWithIndex& operator=(WriteBatchWithIndex&&) noexcept;

  // Writes. Each returns an error only for Merge failures of a fully foldable
  // chain (malformed operands); record buffering itself never fails.
  Status Put(std::string_view key, std::string_view value);
  Status Delete(std::string_view key);
  Status SingleDelete(std::string_view key);
  Status Merge(std::string_view key, std::string_view value);

  // Nested save points.
  void SetSavePoint();
  // Roll back every record appended after the most recent save point and
  // restore both the byte buffer and the index to that state. The save point
  // is consumed. Returns InvalidArgument when no save point exists.
  Status RollbackToSavePoint();
  // Drop the most recent save point without touching buffered records.
  Status PopSavePoint();
  bool HasSavePoint() const;

  // Remove every buffered record and every save point.
  void Clear();
  size_t Count() const;
  size_t DataSize() const;
  bool OverwriteKey() const;
  const MergeOperator* GetMergeOperator() const;

  // Point lookup inside the batch only.
  enum class ReadResult { kNotFound, kValue, kTombstone, kMergeOnly };
  ReadResult GetFromBatch(std::string_view key, std::string* value) const;

  // Point lookup against baseline snapshot + uncommitted batch writes.
  Status GetFromBatchAndDB(const KeyValueStore& db, std::string_view key,
                           std::string* value) const;

  // Iterator over the visible batch index only (all keys, including tombstones;
  // tombstone entries report an empty value).
  std::unique_ptr<Iterator> NewIterator() const;

  // Merged bidirectional iterator over baseline + batch. `base` ownership is
  // transferred to the returned iterator.
  std::unique_ptr<Iterator> NewIteratorWithBase(
      std::unique_ptr<Iterator> base) const;

 private:
  std::unique_ptr<detail::Impl> impl_;
};

}  // namespace wbwi

#endif  // WBWI_WRITE_BATCH_WITH_INDEX_H
