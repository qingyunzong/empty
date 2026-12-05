#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "sstable/byte_utils.h"
#include "sstable/status.h"

namespace sstable {

class BlockBuilder {
 public:
  explicit BlockBuilder(int restart_interval = 16);

  void Reset();
  void Reset(int restart_interval);

  Status Add(ByteSlice key, ByteSlice value);
  Status Finish();

  const std::string& bytes() const { return buffer_; }
  size_t EstimatedSize() const;
  uint32_t num_restarts() const {
    return static_cast<uint32_t>(restart_offsets_.size());
  }
  int restart_interval() const { return restart_interval_; }
  bool finished() const { return finished_; }

 private:
  int restart_interval_;
  std::string buffer_;
  std::vector<uint32_t> restart_offsets_;
  std::string last_key_;
  uint64_t entry_count_ = 0;
  bool has_last_key_ = false;
 bool finished_ = false;
};

class Block;

class BlockIterator {
 public:
  BlockIterator() = default;
  explicit BlockIterator(const Block& block);

  void Seek(ByteSlice target);
  void SeekForPrev(ByteSlice target);
  void SeekToFirst();
  void SeekToLast();
  void Next();
  void Prev();

  bool Valid() const { return valid_; }
  ByteSlice key() const {
    return ByteSlice(decoded_key_.data(), decoded_key_.size());
  }
  ByteSlice value() const { return decoded_value_; }
  const Status& status() const { return status_; }

 private:
  void Fail(Status status);
  void SeekToRestart(uint32_t restart_index);
  void AdvanceToNextEntry();
  bool DecodeAt(size_t offset);

  const Block* block_ = nullptr;
  std::string decoded_key_;
  ByteSlice decoded_value_;
  size_t entry_offset_ = 0;
  size_t entry_end_ = 0;
  uint32_t restart_index_ = 0;
  bool valid_ = false;
  Status status_;
};

class Block {
 public:
  static Result<Block> Parse(std::string contents);
  static Result<Block> Parse(ByteSlice contents);

  Block() = default;

  const std::string& bytes() const { return data_; }
  uint32_t num_restarts() const { return num_restarts_; }
  uint32_t restart_offset(uint32_t index) const;
  size_t restart_array_offset() const { return restart_array_offset_; }
  size_t entry_region_end() const { return entry_region_end_; }

  BlockIterator NewIterator() const { return BlockIterator(*this); }
  Status Validate() const;
  Status ReadRestartKey(uint32_t index, std::string* key) const;
  uint32_t FindRestartSegment(size_t offset) const;

 private:
  explicit Block(std::string contents);
  Status ParseMetadata();

  std::string data_;
  size_t restart_array_offset_ = 0;
  size_t entry_region_end_ = 0;
  uint32_t num_restarts_ = 0;
};

}  // namespace sstable
