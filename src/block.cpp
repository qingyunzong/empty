#include "sstable/block.h"

#include <algorithm>
#include <limits>

namespace sstable {

namespace {

struct EntryLayout {
  size_t next_offset = 0;
  uint32_t shared_bytes = 0;
  uint32_t unshared_bytes = 0;
  uint32_t value_length = 0;
  ByteSlice key_delta;
  ByteSlice value;
};

size_t CommonPrefixLength(ByteSlice left, ByteSlice right) {
  const size_t limit = std::min(left.size(), right.size());
  size_t length = 0;
  while (length < limit && left[length] == right[length]) {
    ++length;
  }
  return length;
}

bool ParseEntry(const std::string& data, size_t offset, size_t limit,
                EntryLayout* entry, Status* status) {
  if (offset > limit || limit > data.size()) {
    *status = Status::Corruption("block entry offset is outside the block");
    return false;
  }

  size_t position = offset;
  if (!ReadVarint32(data, &position, &entry->shared_bytes)) {
    *status = Status::Corruption("malformed shared_bytes varint");
    return false;
  }
  if (!ReadVarint32(data, &position, &entry->unshared_bytes)) {
    *status = Status::Corruption("malformed unshared_bytes varint");
    return false;
  }
  if (!ReadVarint32(data, &position, &entry->value_length)) {
    *status = Status::Corruption("malformed value_len varint");
    return false;
  }

  const size_t key_delta_offset = position;
  if (entry->unshared_bytes > data.size() - key_delta_offset) {
    *status = Status::Corruption("key delta extends past block");
    return false;
  }
  entry->key_delta =
      ByteSlice(data.data() + key_delta_offset, entry->unshared_bytes);

  const size_t value_offset = key_delta_offset + entry->unshared_bytes;
  if (entry->value_length > data.size() - value_offset) {
    *status = Status::Corruption("value extends past block");
    return false;
  }
  entry->value = ByteSlice(data.data() + value_offset, entry->value_length);

  entry->next_offset = value_offset + entry->value_length;
  if (entry->next_offset > limit) {
    *status = Status::Corruption("block entry extends into restart array");
    return false;
  }
  return true;
}

}  // namespace

BlockBuilder::BlockBuilder(int restart_interval)
    : restart_interval_(restart_interval < 1 ? 1 : restart_interval) {}

void BlockBuilder::Reset() {
  *this = BlockBuilder(restart_interval_);
}

void BlockBuilder::Reset(int restart_interval) {
  restart_interval_ = restart_interval < 1 ? 1 : restart_interval;
  Reset();
}

Status BlockBuilder::Add(ByteSlice key, ByteSlice value) {
  if (finished_) return Status::InvalidArgument("block builder is finished");
  if (key.size() > std::numeric_limits<uint32_t>::max() ||
      value.size() > std::numeric_limits<uint32_t>::max() ||
      buffer_.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("block entry is too large");
  }
  if (has_last_key_ && CompareBytes(key, last_key_) <= 0) {
    return Status::InvalidArgument("block keys must be strictly increasing");
  }

  uint32_t shared_bytes = 0;
  if (entry_count_ % static_cast<uint64_t>(restart_interval_) == 0) {
    if (buffer_.size() > std::numeric_limits<uint32_t>::max()) {
      return Status::InvalidArgument("block restart offset is too large");
    }
    restart_offsets_.push_back(static_cast<uint32_t>(buffer_.size()));
  } else {
    shared_bytes = static_cast<uint32_t>(CommonPrefixLength(last_key_, key));
  }

  const uint32_t unshared_bytes =
      static_cast<uint32_t>(key.size() - shared_bytes);
  const uint32_t value_length = static_cast<uint32_t>(value.size());

  AppendVarint32(&buffer_, shared_bytes);
  AppendVarint32(&buffer_, unshared_bytes);
  AppendVarint32(&buffer_, value_length);
  if (unshared_bytes != 0) {
    buffer_.append(key.data() + shared_bytes, unshared_bytes);
  }
  if (value_length != 0) {
    buffer_.append(value.data(), value_length);
  }

  last_key_.assign(key.data(), key.size());
  has_last_key_ = true;
  ++entry_count_;
  return Status::Ok();
}

Status BlockBuilder::Finish() {
  if (finished_) return Status::Ok();
  if (restart_offsets_.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("too many restart points");
  }
  for (uint32_t offset : restart_offsets_) {
    AppendFixed32LE(&buffer_, offset);
  }
  AppendFixed32LE(&buffer_, static_cast<uint32_t>(restart_offsets_.size()));
  finished_ = true;
  return Status::Ok();
}

size_t BlockBuilder::EstimatedSize() const {
  const uint64_t trailer_size =
      static_cast<uint64_t>(restart_offsets_.size()) * sizeof(uint32_t) +
      sizeof(uint32_t);
  return buffer_.size() + static_cast<size_t>(trailer_size);
}

BlockIterator::BlockIterator(const Block& block) : block_(&block) {}

void BlockIterator::Fail(Status status) {
  valid_ = false;
  decoded_value_ = ByteSlice();
  status_ = std::move(status);
}

bool BlockIterator::DecodeAt(size_t offset) {
  if (block_ == nullptr) {
    Fail(Status::Corruption("iterator has no block"));
    return false;
  }

  EntryLayout entry;
  Status parse_status;
  if (!ParseEntry(block_->bytes(), offset, block_->entry_region_end(), &entry,
                  &parse_status)) {
    Fail(std::move(parse_status));
    return false;
  }
  if (entry.shared_bytes > decoded_key_.size()) {
    Fail(Status::Corruption("shared prefix is larger than decoded key"));
    return false;
  }

  decoded_key_.resize(entry.shared_bytes);
  if (!entry.key_delta.empty()) {
    decoded_key_.append(entry.key_delta.data(), entry.key_delta.size());
  }
  decoded_value_ = entry.value;
  entry_offset_ = offset;
  entry_end_ = entry.next_offset;
  valid_ = true;
  status_ = Status::Ok();
  return true;
}

void BlockIterator::SeekToRestart(uint32_t restart_index) {
  if (block_ == nullptr || restart_index >= block_->num_restarts()) {
    Fail(Status::Corruption("invalid restart point index"));
    return;
  }
  restart_index_ = restart_index;
  decoded_key_.clear();
  DecodeAt(block_->restart_offset(restart_index));
}

void BlockIterator::AdvanceToNextEntry() {
  if (!valid_ || block_ == nullptr) return;

  const size_t next_offset = entry_end_;
  if (next_offset >= block_->entry_region_end()) {
    valid_ = false;
    decoded_value_ = ByteSlice();
    return;
  }

  if (restart_index_ + 1 < block_->num_restarts() &&
      next_offset == block_->restart_offset(restart_index_ + 1)) {
    ++restart_index_;
  }
  DecodeAt(next_offset);
}

void BlockIterator::Seek(ByteSlice target) {
  if (block_ == nullptr || block_->num_restarts() == 0) {
    valid_ = false;
    decoded_value_ = ByteSlice();
    status_ = Status::Ok();
    return;
  }
  status_ = Status::Ok();

  uint32_t low = 0;
  uint32_t high = block_->num_restarts();
  while (low < high) {
    const uint32_t middle = low + (high - low) / 2;
    std::string restart_key;
    const Status key_status = block_->ReadRestartKey(middle, &restart_key);
    if (!key_status.ok()) {
      Fail(key_status);
      return;
    }
    if (CompareBytes(restart_key, target) < 0) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }

  uint32_t segment = block_->num_restarts() - 1;
  if (low < block_->num_restarts()) {
    std::string restart_key;
    const Status key_status = block_->ReadRestartKey(low, &restart_key);
    if (!key_status.ok()) {
      Fail(key_status);
      return;
    }
    const int comparison = CompareBytes(restart_key, target);
    if (comparison == 0) {
      segment = low;
    } else if (comparison > 0) {
      segment = (low == 0 ? 0 : low - 1);
    } else {
      segment = low;
    }
  }

  SeekToRestart(segment);
  while (valid_ && CompareBytes(decoded_key_, target) < 0) {
    AdvanceToNextEntry();
  }
}

void BlockIterator::SeekForPrev(ByteSlice target) {
  if (block_ == nullptr || block_->num_restarts() == 0) {
    valid_ = false;
    decoded_value_ = ByteSlice();
    status_ = Status::Ok();
    return;
  }
  status_ = Status::Ok();

  uint32_t low = 0;
  uint32_t high = block_->num_restarts();
  while (low < high) {
    const uint32_t middle = low + (high - low) / 2;
    std::string restart_key;
    const Status key_status = block_->ReadRestartKey(middle, &restart_key);
    if (!key_status.ok()) {
      Fail(key_status);
      return;
    }
    if (CompareBytes(restart_key, target) <= 0) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }

  if (low == 0) {
    valid_ = false;
    decoded_value_ = ByteSlice();
    status_ = Status::Ok();
    return;
  }

  SeekToRestart(low - 1);
  while (valid_) {
    const int comparison = CompareBytes(decoded_key_, target);
    if (comparison == 0) return;
    if (comparison > 0) {
      Prev();
      return;
    }
    if (entry_end_ >= block_->entry_region_end()) return;
    AdvanceToNextEntry();
  }
}

void BlockIterator::SeekToFirst() {
  if (block_ == nullptr || block_->num_restarts() == 0) {
    valid_ = false;
    decoded_value_ = ByteSlice();
    status_ = Status::Ok();
    return;
  }
  SeekToRestart(0);
}

void BlockIterator::SeekToLast() {
  if (block_ == nullptr || block_->num_restarts() == 0) {
    valid_ = false;
    decoded_value_ = ByteSlice();
    status_ = Status::Ok();
    return;
  }
  SeekToRestart(block_->num_restarts() - 1);
  while (valid_ && entry_end_ < block_->entry_region_end()) {
    AdvanceToNextEntry();
  }
}

void BlockIterator::Next() {
  AdvanceToNextEntry();
}

void BlockIterator::Prev() {
  if (!valid_ || block_ == nullptr) return;
  status_ = Status::Ok();

  const size_t current_offset = entry_offset_;
  const uint32_t current_segment =
      block_->FindRestartSegment(current_offset);

  if (current_offset == block_->restart_offset(current_segment)) {
    if (current_segment == 0) {
      valid_ = false;
      decoded_value_ = ByteSlice();
      return;
    }

    const uint32_t previous_segment = current_segment - 1;
    const size_t boundary_offset = block_->restart_offset(current_segment);
    SeekToRestart(previous_segment);
    if (!valid_) return;
    while (entry_end_ < boundary_offset) {
      AdvanceToNextEntry();
      if (!valid_) return;
    }
    return;
  }

  const size_t target_offset = current_offset;
  SeekToRestart(current_segment);
  if (!valid_) return;
  while (entry_end_ != target_offset) {
    AdvanceToNextEntry();
    if (!valid_) return;
  }
}

Block::Block(std::string contents) : data_(std::move(contents)) {}

Result<Block> Block::Parse(std::string contents) {
  Block block(std::move(contents));
  const Status metadata_status = block.ParseMetadata();
  if (!metadata_status.ok()) return Result<Block>(metadata_status);
  const Status validation_status = block.Validate();
  if (!validation_status.ok()) return Result<Block>(validation_status);
  return Result<Block>(std::move(block));
}

Result<Block> Block::Parse(ByteSlice contents) {
  return Parse(std::string(contents.data(), contents.size()));
}

Status Block::ParseMetadata() {
  if (data_.size() < sizeof(uint32_t)) {
    return Status::Corruption("block is shorter than restart count");
  }
  const uint8_t* tail =
      reinterpret_cast<const uint8_t*>(data_.data() + data_.size() - 4);
  num_restarts_ = DecodeFixed32LE(tail);

  const uint64_t trailer_bytes =
      static_cast<uint64_t>(sizeof(uint32_t)) *
      (static_cast<uint64_t>(num_restarts_) + 1);
  if (trailer_bytes > data_.size()) {
    return Status::Corruption("restart array exceeds block size");
  }

  restart_array_offset_ =
      data_.size() - static_cast<size_t>(trailer_bytes);
  entry_region_end_ = restart_array_offset_;

  uint32_t previous_offset = 0;
  for (uint32_t i = 0; i < num_restarts_; ++i) {
    const size_t offset_position =
        restart_array_offset_ + static_cast<size_t>(i) * sizeof(uint32_t);
    const uint32_t offset = DecodeFixed32LE(
        reinterpret_cast<const uint8_t*>(data_.data() + offset_position));
    if (offset >= entry_region_end_) {
      return Status::Corruption("restart offset points outside entry region");
    }
    if (i > 0 && offset <= previous_offset) {
      return Status::Corruption("restart offsets are not strictly increasing");
    }
    previous_offset = offset;
  }
  if (num_restarts_ > 0 && restart_offset(0) != 0) {
    return Status::Corruption("first restart point must be at block offset zero");
  }
  return Status::Ok();
}

uint32_t Block::restart_offset(uint32_t index) const {
  const size_t position =
      restart_array_offset_ + static_cast<size_t>(index) * sizeof(uint32_t);
  return DecodeFixed32LE(reinterpret_cast<const uint8_t*>(data_.data() +
                                                         position));
}

Status Block::Validate() const {
  for (uint32_t i = 0; i < num_restarts_; ++i) {
    EntryLayout entry;
    Status parse_status;
    if (!ParseEntry(data_, restart_offset(i), entry_region_end_, &entry,
                    &parse_status)) {
      return parse_status;
    }
    if (entry.shared_bytes != 0) {
      return Status::Corruption("restart point does not store a full key");
    }
  }

  std::vector<size_t> entry_boundaries;
  size_t offset = 0;
  while (offset < entry_region_end_) {
    EntryLayout entry;
    Status parse_status;
    if (!ParseEntry(data_, offset, entry_region_end_, &entry, &parse_status)) {
      return parse_status;
    }
    entry_boundaries.push_back(offset);
    offset = entry.next_offset;
  }
  if (offset != entry_region_end_) {
    return Status::Corruption("entry region has trailing or missing bytes");
  }

  for (uint32_t i = 0; i < num_restarts_; ++i) {
    const size_t restart = static_cast<size_t>(restart_offset(i));
    if (!std::binary_search(entry_boundaries.begin(), entry_boundaries.end(),
                            restart)) {
      return Status::Corruption("restart offset is not an entry boundary");
    }
  }

  BlockIterator iterator(*this);
  iterator.SeekToFirst();
  while (iterator.Valid()) {
    if (!iterator.status().ok()) return iterator.status();
    iterator.Next();
  }
  if (!iterator.status().ok()) return iterator.status();
  return Status::Ok();
}

Status Block::ReadRestartKey(uint32_t index, std::string* key) const {
  if (key == nullptr || index >= num_restarts_) {
    return Status::InvalidArgument("invalid restart key request");
  }
  EntryLayout entry;
  Status parse_status;
  if (!ParseEntry(data_, restart_offset(index), entry_region_end_, &entry,
                  &parse_status)) {
    return parse_status;
  }
  if (entry.shared_bytes != 0) {
    return Status::Corruption("restart point does not store a full key");
  }
  key->assign(entry.key_delta.data(), entry.key_delta.size());
  return Status::Ok();
}

uint32_t Block::FindRestartSegment(size_t offset) const {
  uint32_t low = 0;
  uint32_t high = num_restarts_;
  while (low < high) {
    const uint32_t middle = low + (high - low) / 2;
    if (restart_offset(middle) <= offset) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  if (low == 0) return 0;
  return low - 1;
}

}  // namespace sstable
