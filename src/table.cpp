#include "sstable/table.h"

#include <limits>
#include <utility>

#include "sstable/byte_utils.h"
#include "sstable/separator.h"

namespace sstable {

namespace {

bool FrameFits(uint64_t offset, uint32_t payload_size, size_t limit) {
  const uint64_t frame_size = static_cast<uint64_t>(payload_size) + 4ULL;
  return offset <= static_cast<uint64_t>(limit) &&
         frame_size <= static_cast<uint64_t>(limit) - offset;
}

uint32_t CheckedPayloadSize(const std::string& payload, Status* status) {
  if (payload.size() > std::numeric_limits<uint32_t>::max()) {
    *status = Status::InvalidArgument("block payload is too large");
    return 0;
  }
  return static_cast<uint32_t>(payload.size());
}

}  // namespace

TableBuilder::TableBuilder(TableOptions options) : options_(options) {
  if (options_.restart_interval < 1) options_.restart_interval = 16;
  if (options_.data_block_size == 0) options_.data_block_size = 4096;
  if (options_.index_block_size == 0) options_.index_block_size = 4096;
}

Status TableBuilder::Add(ByteSlice key, ByteSlice value) {
  if (finished_) return Status::InvalidArgument("table builder is finished");
  if (has_last_key_ && CompareBytes(key, last_key_) <= 0) {
    return Status::InvalidArgument("table keys must be strictly increasing");
  }

  if (!data_block_open_) {
    data_builder_.Reset(options_.restart_interval);
    current_data_first_key_.assign(key.data(), key.size());
    data_block_open_ = true;
  }

  Status add_status = data_builder_.Add(key, value);
  if (!add_status.ok()) return add_status;

  last_key_.assign(key.data(), key.size());
  has_last_key_ = true;
  ++key_count_;

  if (data_builder_.EstimatedSize() >= options_.data_block_size) {
    return FlushDataBlock();
  }
  return Status::Ok();
}

Status TableBuilder::FlushDataBlock() {
  Status finish_status = data_builder_.Finish();
  if (!finish_status.ok()) return finish_status;

  const std::string payload = data_builder_.bytes();
  Status size_status = Status::Ok();
  const uint32_t payload_size = CheckedPayloadSize(payload, &size_status);
  if (!size_status.ok()) return size_status;

  const uint32_t crc = Crc32c(payload);
  BlockHandle handle;
  handle.offset = data_section_.size();
  handle.size = payload_size;
  handle.crc32c = crc;

  data_section_.append(payload);
  AppendFixed32LE(&data_section_, crc);

  DataBlockInfo info;
  info.handle = handle;
  info.first_key = current_data_first_key_;
  info.last_key = last_key_;
  data_blocks_.push_back(std::move(info));

  data_block_open_ = false;
  current_data_first_key_.clear();
  return Status::Ok();
}

Status TableBuilder::BuildIndexPartitions(
    std::vector<PartitionBuild>* partitions) const {
  BlockBuilder index_builder(options_.restart_interval);
  size_t range_start = 0;

  for (size_t i = 0; i < index_entries_.size(); ++i) {
    Status add_status =
        index_builder.Add(index_entries_[i].key,
                           index_entries_[i].encoded_handle);
    if (!add_status.ok()) return add_status;

    if (index_builder.EstimatedSize() >= options_.index_block_size) {
      Status finish_status = index_builder.Finish();
      if (!finish_status.ok()) return finish_status;

      PartitionBuild partition;
      partition.payload = index_builder.bytes();
      Status size_status = Status::Ok();
      partition.handle.size =
          CheckedPayloadSize(partition.payload, &size_status);
      if (!size_status.ok()) return size_status;
      partition.handle.crc32c = Crc32c(partition.payload);
      partition.data_start = range_start;
      partition.data_end = i;
      partitions->push_back(std::move(partition));

      index_builder.Reset(options_.restart_interval);
      range_start = i + 1;
    }
  }

  if (range_start < index_entries_.size()) {
    Status finish_status = index_builder.Finish();
    if (!finish_status.ok()) return finish_status;

    PartitionBuild partition;
    partition.payload = index_builder.bytes();
    Status size_status = Status::Ok();
    partition.handle.size = CheckedPayloadSize(partition.payload, &size_status);
    if (!size_status.ok()) return size_status;
    partition.handle.crc32c = Crc32c(partition.payload);
    partition.data_start = range_start;
    partition.data_end = index_entries_.size() - 1;
    partitions->push_back(std::move(partition));
  }

  return Status::Ok();
}

Status TableBuilder::AssembleFile(
    const std::vector<PartitionBuild>& partitions,
    std::string* output) const {
  output->clear();
  output->reserve(data_section_.size() + partitions.size() * 64 +
                  kFooterSize);
  output->append(data_section_);

  std::vector<BlockHandle> located_partitions;
  located_partitions.reserve(partitions.size());
  for (const PartitionBuild& partition : partitions) {
    BlockHandle handle;
    handle.offset = output->size();
    handle.size = partition.handle.size;
    handle.crc32c = partition.handle.crc32c;
    output->append(partition.payload);
    AppendFixed32LE(output, handle.crc32c);
    located_partitions.push_back(handle);
  }

  BlockBuilder top_builder(options_.restart_interval);
  for (size_t p = 0; p < partitions.size(); ++p) {
    std::string top_key;
    const PartitionBuild& current = partitions[p];
    if (p + 1 < partitions.size()) {
      const PartitionBuild& next = partitions[p + 1];
      top_key = FindShortestSeparator(
          data_blocks_[current.data_end].last_key,
          data_blocks_[next.data_start].first_key);
    } else {
      top_key = FindShortSuccessor(data_blocks_[current.data_end].last_key);
    }

    Status add_status =
        top_builder.Add(top_key, located_partitions[p].Encode());
    if (!add_status.ok()) return add_status;
  }

  Status top_finish = top_builder.Finish();
  if (!top_finish.ok()) return top_finish;

  const std::string top_payload = top_builder.bytes();
  Status size_status = Status::Ok();
  const uint32_t top_size = CheckedPayloadSize(top_payload, &size_status);
  if (!size_status.ok()) return size_status;
  const uint32_t top_crc = Crc32c(top_payload);

  Footer footer;
  footer.top_index_offset = output->size();
  footer.top_index_size = top_size;
  footer.top_index_crc32c = top_crc;
  footer.data_block_count = static_cast<uint32_t>(data_blocks_.size());
  footer.index_partition_count =
      static_cast<uint32_t>(partitions.size());
  footer.key_count = key_count_;

  output->append(top_payload);
  AppendFixed32LE(output, top_crc);
  output->append(footer.Encode());
  return Status::Ok();
}

Result<std::string> TableBuilder::Finish() {
  if (finished_) {
    return Result<std::string>(Status::InvalidArgument("table is already finished"));
  }
  if (key_count_ == 0) {
    return Result<std::string>(Status::InvalidArgument("cannot finish an empty table"));
  }

  if (data_block_open_) {
    Status flush_status = FlushDataBlock();
    if (!flush_status.ok()) return Result<std::string>(flush_status);
  }

  index_entries_.clear();
  index_entries_.reserve(data_blocks_.size());
  for (size_t i = 0; i < data_blocks_.size(); ++i) {
    std::string separator;
    if (i + 1 < data_blocks_.size()) {
      separator = FindShortestSeparator(data_blocks_[i].last_key,
                                        data_blocks_[i + 1].first_key);
    } else {
      separator = FindShortSuccessor(data_blocks_[i].last_key);
    }
    index_entries_.push_back(
        IndexEntry{std::move(separator), data_blocks_[i].handle.Encode()});
  }

  std::vector<PartitionBuild> partitions;
  Status partition_status = BuildIndexPartitions(&partitions);
  if (!partition_status.ok()) {
    return Result<std::string>(partition_status);
  }
  if (partitions.empty()) {
    return Result<std::string>(Status::Corruption("index partitioning produced no blocks"));
  }

  std::string table_bytes;
  Status assemble_status = AssembleFile(partitions, &table_bytes);
  if (!assemble_status.ok()) {
    return Result<std::string>(assemble_status);
  }

  finished_ = true;
  return Result<std::string>(std::move(table_bytes));
}

TableReader::TableReader(std::string file_bytes, Footer footer,
                         Block top_index,
                         std::vector<BlockHandle> partition_handles)
    : file_(std::move(file_bytes)),
      footer_(std::move(footer)),
      top_index_(std::move(top_index)),
      partition_handles_(std::move(partition_handles)) {}

Result<TableReader> TableReader::Open(std::string file_bytes) {
  if (file_bytes.size() < kFooterSize) {
    return Result<TableReader>(Status::Corruption("SSTable is shorter than footer"));
  }

  const size_t footer_offset = file_bytes.size() - kFooterSize;
  Result<Footer> footer_result =
      Footer::Decode(ByteSlice(file_bytes.data() + footer_offset, kFooterSize));
  if (!footer_result.ok()) return Result<TableReader>(footer_result.status());
  Footer footer = footer_result.Take();

  if (!FrameFits(footer.top_index_offset, footer.top_index_size,
                  footer_offset)) {
    return Result<TableReader>(
        Status::Corruption("top index frame is outside the file"));
  }

  const size_t top_offset = static_cast<size_t>(footer.top_index_offset);
  const size_t top_size = static_cast<size_t>(footer.top_index_size);
  const uint32_t top_trailer_crc = DecodeFixed32LE(
      reinterpret_cast<const uint8_t*>(file_bytes.data() + top_offset +
                                       top_size));
  const uint32_t top_actual_crc =
      Crc32c(ByteSlice(file_bytes.data() + top_offset, top_size));
  if (top_actual_crc != footer.top_index_crc32c ||
      top_trailer_crc != footer.top_index_crc32c) {
    return Result<TableReader>(
        Status::Corruption("top index CRC32C mismatch"));
  }

  Result<Block> top_result = Block::Parse(
      ByteSlice(file_bytes.data() + top_offset, top_size));
  if (!top_result.ok()) return Result<TableReader>(top_result.status());
  Block top_index = top_result.Take();

  std::vector<BlockHandle> partition_handles;
  uint32_t top_entry_count = 0;
  BlockIterator top_iterator = top_index.NewIterator();
  for (top_iterator.SeekToFirst(); top_iterator.Valid();
       top_iterator.Next()) {
    BlockHandle handle;
    Status handle_status = BlockHandle::Decode(top_iterator.value(), &handle);
    if (!handle_status.ok()) {
      return Result<TableReader>(handle_status);
    }
    if (!FrameFits(handle.offset, handle.size, footer_offset)) {
      return Result<TableReader>(
          Status::Corruption("index partition frame is outside the file"));
    }
    partition_handles.push_back(handle);
    ++top_entry_count;
  }
  if (!top_iterator.status().ok()) {
    return Result<TableReader>(top_iterator.status());
  }
  if (top_entry_count != footer.index_partition_count ||
      partition_handles.size() != footer.index_partition_count) {
    return Result<TableReader>(
        Status::Corruption("footer partition count does not match top index"));
  }
  if (footer.data_block_count == 0 || footer.key_count == 0) {
    return Result<TableReader>(Status::Corruption("table has no data blocks"));
  }

  TableReader reader(std::move(file_bytes), std::move(footer),
                    std::move(top_index), std::move(partition_handles));
  return Result<TableReader>(std::move(reader));
}

Result<std::shared_ptr<Block>> TableReader::LoadBlock(
    const BlockHandle& handle) const {
  auto cached = block_cache_.find(handle.offset);
  if (cached != block_cache_.end()) {
    return Result<std::shared_ptr<Block>>(cached->second);
  }

  if (!FrameFits(handle.offset, handle.size, file_.size())) {
    return Result<std::shared_ptr<Block>>(
        Status::Corruption("block frame is outside the file"));
  }

  const size_t payload_offset = static_cast<size_t>(handle.offset);
  const size_t payload_size = static_cast<size_t>(handle.size);
  const uint32_t trailer_crc = DecodeFixed32LE(
      reinterpret_cast<const uint8_t*>(file_.data() + payload_offset +
                                       payload_size));
  const uint32_t actual_crc =
      Crc32c(ByteSlice(file_.data() + payload_offset, payload_size));
  if (actual_crc != handle.crc32c || trailer_crc != handle.crc32c) {
    return Result<std::shared_ptr<Block>>(
        Status::Corruption("block CRC32C mismatch"));
  }

  Result<Block> block_result = Block::Parse(
      ByteSlice(file_.data() + payload_offset, payload_size));
  if (!block_result.ok()) {
    return Result<std::shared_ptr<Block>>(block_result.status());
  }

  auto block = std::make_shared<Block>(block_result.Take());
  block_cache_.emplace(handle.offset, block);
  return Result<std::shared_ptr<Block>>(block);
}

Status TableReader::Get(ByteSlice key, std::string* value) const {
  if (value == nullptr) return Status::InvalidArgument("null value output");
  TableIterator iterator = NewIterator();
  iterator.Seek(key);
  if (!iterator.status().ok()) return iterator.status();
  if (iterator.Valid() && CompareBytes(iterator.key(), key) == 0) {
    *value = std::string(iterator.value());
    return Status::Ok();
  }
  return Status::NotFound("key not found");
}

TableIterator::TableIterator(const TableReader& reader)
    : table_(reader), top_iter_(reader.top_index()) {}

void TableIterator::Fail(Status status) {
  valid_ = false;
  key_store_.clear();
  value_store_.clear();
  status_ = std::move(status);
}

void TableIterator::RefreshCurrent() {
  if (!data_iter_) {
    Fail(Status::Corruption("data iterator is missing"));
    return;
  }
  if (!data_iter_->status().ok()) {
    Fail(data_iter_->status());
    return;
  }
  if (!data_iter_->Valid()) {
    valid_ = false;
    key_store_.clear();
    value_store_.clear();
    status_ = Status::Ok();
    return;
  }

  key_store_ = std::string(data_iter_->key());
  value_store_ = std::string(data_iter_->value());
  valid_ = true;
  status_ = Status::Ok();
}

bool TableIterator::OpenPartitionFromTop() {
  if (!top_iter_.Valid()) {
    Fail(Status::Corruption("top index iterator has no current partition"));
    return false;
  }

  BlockHandle partition_handle;
  Status handle_status =
      BlockHandle::Decode(top_iter_.value(), &partition_handle);
  if (!handle_status.ok()) {
    Fail(handle_status);
    return false;
  }

  Result<std::shared_ptr<Block>> partition_result =
      table_.LoadBlock(partition_handle);
  if (!partition_result.ok()) {
    Fail(partition_result.status());
    return false;
  }

  partition_block_ = partition_result.value();
  index_iter_ = std::make_unique<BlockIterator>(*partition_block_);
  return true;
}

bool TableIterator::LoadDataFromIndex(bool seek_to_first, bool seek_to_last,
                                     ByteSlice target) {
  if (!index_iter_ || !index_iter_->Valid()) {
    Fail(Status::Corruption("index iterator has no current data block"));
    return false;
  }

  BlockHandle data_handle;
  Status handle_status =
      BlockHandle::Decode(index_iter_->value(), &data_handle);
  if (!handle_status.ok()) {
    Fail(handle_status);
    return false;
  }

  Result<std::shared_ptr<Block>> data_result = table_.LoadBlock(data_handle);
  if (!data_result.ok()) {
    Fail(data_result.status());
    return false;
  }

  data_block_ = data_result.value();
  data_iter_ = std::make_unique<BlockIterator>(*data_block_);
  if (seek_to_first) {
    data_iter_->SeekToFirst();
  } else if (seek_to_last) {
    data_iter_->SeekToLast();
  } else {
    data_iter_->Seek(target);
  }

  if (!data_iter_->status().ok()) {
    Fail(data_iter_->status());
    return false;
  }
  RefreshCurrent();
  return status_.ok();
}

bool TableIterator::MoveToNextPartition() {
  top_iter_.Next();
  if (!top_iter_.status().ok()) {
    Fail(top_iter_.status());
    return false;
  }
  if (!top_iter_.Valid()) {
    valid_ = false;
    key_store_.clear();
    value_store_.clear();
    status_ = Status::Ok();
    return false;
  }
  if (!OpenPartitionFromTop()) return false;

  index_iter_->SeekToFirst();
  if (!index_iter_->status().ok()) {
    Fail(index_iter_->status());
    return false;
  }
  if (!index_iter_->Valid()) {
    Fail(Status::Corruption("index partition is empty"));
    return false;
  }
  return LoadDataFromIndex(true, false, ByteSlice());
}

bool TableIterator::MoveToNextDataBlock() {
  if (index_iter_) {
    index_iter_->Next();
    if (!index_iter_->status().ok()) {
      Fail(index_iter_->status());
      return false;
    }
    if (index_iter_->Valid()) {
      return LoadDataFromIndex(true, false, ByteSlice());
    }
  }
  return MoveToNextPartition();
}

void TableIterator::Seek(ByteSlice target) {
  valid_ = false;
  key_store_.clear();
  value_store_.clear();
  status_ = Status::Ok();

  top_iter_.Seek(target);
  if (!top_iter_.status().ok()) {
    Fail(top_iter_.status());
    return;
  }
  if (!top_iter_.Valid()) {
    valid_ = false;
    status_ = Status::Ok();
    return;
  }

  if (!OpenPartitionFromTop()) return;
  index_iter_->Seek(target);
  if (!index_iter_->status().ok()) {
    Fail(index_iter_->status());
    return;
  }

  while (!index_iter_->Valid() && status_.ok()) {
    if (!MoveToNextPartition()) return;
    index_iter_->Seek(target);
    if (!index_iter_->status().ok()) {
      Fail(index_iter_->status());
      return;
    }
  }
  if (!status_.ok() || !index_iter_->Valid()) return;

  if (!LoadDataFromIndex(false, false, target)) return;
  while (!valid_ && status_.ok()) {
    if (!MoveToNextDataBlock()) return;
    if (!status_.ok() || !data_iter_) return;
    data_iter_->Seek(target);
    if (!data_iter_->status().ok()) {
      Fail(data_iter_->status());
      return;
    }
    RefreshCurrent();
  }
}

void TableIterator::SeekForPrev(ByteSlice target) {
  Seek(target);
  if (!status_.ok()) return;
  if (valid_) {
    if (CompareBytes(key_store_, target) == 0) return;
    Prev();
    return;
  }
  SeekToLast();
}

void TableIterator::SeekToFirst() {
  valid_ = false;
  key_store_.clear();
  value_store_.clear();
  status_ = Status::Ok();

  top_iter_.SeekToFirst();
  if (!top_iter_.status().ok()) {
    Fail(top_iter_.status());
    return;
  }
  if (!top_iter_.Valid()) return;
  if (!OpenPartitionFromTop()) return;

  index_iter_->SeekToFirst();
  if (!index_iter_->status().ok()) {
    Fail(index_iter_->status());
    return;
    }
  if (!index_iter_->Valid()) {
    Fail(Status::Corruption("first index partition is empty"));
    return;
  }
  LoadDataFromIndex(true, false, ByteSlice());
}

void TableIterator::SeekToLast() {
  valid_ = false;
  key_store_.clear();
  value_store_.clear();
  status_ = Status::Ok();

  top_iter_.SeekToLast();
  if (!top_iter_.status().ok()) {
    Fail(top_iter_.status());
    return;
  }
  if (!top_iter_.Valid()) return;
  if (!OpenPartitionFromTop()) return;

  index_iter_->SeekToLast();
  if (!index_iter_->status().ok()) {
    Fail(index_iter_->status());
    return;
  }
  if (!index_iter_->Valid()) {
    Fail(Status::Corruption("last index partition is empty"));
    return;
  }
  LoadDataFromIndex(false, true, ByteSlice());
}

void TableIterator::Next() {
  if (!valid_) return;
  if (!data_iter_) {
    Fail(Status::Corruption("table iterator has no data block"));
    return;
  }

  data_iter_->Next();
  if (!data_iter_->status().ok()) {
    Fail(data_iter_->status());
    return;
  }
  if (data_iter_->Valid()) {
    RefreshCurrent();
    return;
  }
  MoveToNextDataBlock();
}

void TableIterator::Prev() {
  if (!valid_) return;
  if (!data_iter_) {
    Fail(Status::Corruption("table iterator has no data block"));
    return;
  }

  data_iter_->Prev();
  if (!data_iter_->status().ok()) {
    Fail(data_iter_->status());
    return;
  }
  if (data_iter_->Valid()) {
    RefreshCurrent();
    return;
  }

  if (!index_iter_) {
    Fail(Status::Corruption("table iterator has no index block"));
    return;
  }
  index_iter_->Prev();
  if (!index_iter_->status().ok()) {
    Fail(index_iter_->status());
    return;
  }

  if (index_iter_->Valid()) {
    LoadDataFromIndex(false, true, ByteSlice());
    return;
  }

  top_iter_.Prev();
  if (!top_iter_.status().ok()) {
    Fail(top_iter_.status());
    return;
  }
  if (!top_iter_.Valid()) {
    valid_ = false;
    key_store_.clear();
    value_store_.clear();
    status_ = Status::Ok();
    return;
  }

  if (!OpenPartitionFromTop()) return;
  index_iter_->SeekToLast();
  if (!index_iter_->status().ok()) {
    Fail(index_iter_->status());
    return;
  }
  if (!index_iter_->Valid()) {
    Fail(Status::Corruption("previous index partition is empty"));
    return;
  }
  LoadDataFromIndex(false, true, ByteSlice());
}

}  // namespace sstable
