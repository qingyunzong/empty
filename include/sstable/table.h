#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "sstable/block.h"
#include "sstable/footer.h"

namespace sstable {

struct TableOptions {
  int restart_interval = 16;
  size_t data_block_size = 4096;
  size_t index_block_size = 4096;
};

class TableBuilder {
 public:
  explicit TableBuilder(TableOptions options = TableOptions{});

  Status Add(ByteSlice key, ByteSlice value);
  Result<std::string> Finish();
  uint64_t num_keys() const { return key_count_; }

 private:
  struct DataBlockInfo {
    BlockHandle handle;
    std::string first_key;
    std::string last_key;
  };

  struct IndexEntry {
    std::string key;
    std::string encoded_handle;
  };

  struct PartitionBuild {
    std::string payload;
    BlockHandle handle;
    size_t data_start = 0;
    size_t data_end = 0;
  };

  Status FlushDataBlock();
  Status BuildIndexPartitions(std::vector<PartitionBuild>* partitions) const;
  Status AssembleFile(const std::vector<PartitionBuild>& partitions,
                      std::string* output) const;

  TableOptions options_;
  std::string data_section_;
  BlockBuilder data_builder_;
  bool data_block_open_ = false;
  std::string current_data_first_key_;
  std::vector<DataBlockInfo> data_blocks_;
  std::vector<IndexEntry> index_entries_;
  std::string last_key_;
  bool has_last_key_ = false;
  uint64_t key_count_ = 0;
  bool finished_ = false;
};

class TableIterator;

class TableReader {
 public:
  static Result<TableReader> Open(std::string file_bytes);

  TableIterator NewIterator() const;
  Status Get(ByteSlice key, std::string* value) const;

  const Footer& footer() const { return footer_; }
  const Block& top_index() const { return top_index_; }
  const std::vector<BlockHandle>& partition_handles() const {
    return partition_handles_;
  }
  size_t file_size() const { return file_.size(); }

  Result<std::shared_ptr<Block>> LoadBlock(const BlockHandle& handle) const;

 private:
  TableReader(std::string file_bytes, Footer footer, Block top_index,
              std::vector<BlockHandle> partition_handles);

  std::string file_;
  Footer footer_;
  Block top_index_;
  std::vector<BlockHandle> partition_handles_;
  mutable std::unordered_map<uint64_t, std::shared_ptr<Block>> block_cache_;
};

class TableIterator {
 public:
  explicit TableIterator(const TableReader& reader);

  void Seek(ByteSlice target);
  void SeekForPrev(ByteSlice target);
  void SeekToFirst();
  void SeekToLast();
  void Next();
  void Prev();

  bool Valid() const { return valid_; }
  ByteSlice key() const {
    return ByteSlice(key_store_.data(), key_store_.size());
  }
  ByteSlice value() const {
    return ByteSlice(value_store_.data(), value_store_.size());
  }
  const Status& status() const { return status_; }

 private:
  void Fail(Status status);
  void RefreshCurrent();
  bool OpenPartitionFromTop();
  bool LoadDataFromIndex(bool seek_to_first, bool seek_to_last,
                         ByteSlice target);
  bool MoveToNextDataBlock();
  bool MoveToNextPartition();

  const TableReader& table_;
  BlockIterator top_iter_;
  std::shared_ptr<Block> partition_block_;
  std::unique_ptr<BlockIterator> index_iter_;
  std::shared_ptr<Block> data_block_;
  std::unique_ptr<BlockIterator> data_iter_;
  std::string key_store_;
  std::string value_store_;
  bool valid_ = false;
  Status status_;
};

inline TableIterator TableReader::NewIterator() const {
  return TableIterator(*this);
}

}  // namespace sstable
