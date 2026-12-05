#include <zil/zil.hpp>

#include <algorithm>
#include <cstring>
#include <iostream>

namespace zil {

namespace {

// ---- little-endian field helpers (memcpy-style, alignment safe) -----------

void putU16(uint8_t* p, uint16_t value) {
  p[0] = static_cast<uint8_t>(value & 0xFFu);
  p[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
}

void putU32(uint8_t* p, uint32_t value) {
  for (uint32_t i = 0; i < 4u; ++i) {
    p[i] = static_cast<uint8_t>((value >> (8u * i)) & 0xFFu);
  }
}

void putU64(uint8_t* p, uint64_t value) {
  for (uint32_t i = 0; i < 8u; ++i) {
    p[i] = static_cast<uint8_t>((value >> (8u * i)) & 0xFFULL);
  }
}

uint16_t getU16(const uint8_t* p) {
  return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                               (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t getU32(const uint8_t* p) {
  uint32_t value = 0;
  for (uint32_t i = 0; i < 4u; ++i) {
    value |= static_cast<uint32_t>(p[i]) << (8u * i);
  }
  return value;
}

uint64_t getU64(const uint8_t* p) {
  uint64_t value = 0;
  for (uint32_t i = 0; i < 8u; ++i) {
    value |= static_cast<uint64_t>(p[i]) << (8u * i);
  }
  return value;
}

// ---- CRC-32/IEEE ----------------------------------------------------------

uint32_t crc_table[256];
const bool crc_table_initialized = []() {
  for (uint32_t i = 0; i < 256u; ++i) {
    uint32_t crc = i;
    for (uint32_t bit = 0; bit < 8u; ++bit) {
      if ((crc & 1u) != 0u) {
        crc = 0xEDB88320u ^ (crc >> 1);
      } else {
        crc >>= 1;
      }
    }
    crc_table[i] = crc;
  }
  return true;
}();

uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t length) {
  for (size_t i = 0; i < length; ++i) {
    crc = crc_table[(crc ^ static_cast<uint32_t>(data[i])) & 0xFFu] ^
          (crc >> 8);
  }
  return crc;
}

// CRC over a block while treating the 4 bytes at [zero_off, zero_off+4) as
// zero (the checksum field itself). Avoids mutating/copying the block.
uint32_t crc32BlockWithCrcFieldZeroed(const uint8_t* data, size_t length,
                                      size_t crc_field_offset) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < length; ++i) {
    uint8_t byte = data[i];
    if (i >= crc_field_offset && i < crc_field_offset + 4u) {
      byte = 0;
    }
    crc = crc_table[(crc ^ static_cast<uint32_t>(byte)) & 0xFFu] ^
          (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

// ---- on-disk field offsets ------------------------------------------------

constexpr size_t kHeaderMagicOff = 0;
constexpr size_t kHeaderVersionOff = 4;
constexpr size_t kHeaderBlockSizeOff = 8;
constexpr size_t kHeaderSelfAddrOff = 16;
constexpr size_t kHeaderGenerationOff = 24;
constexpr size_t kHeaderTxgMinOff = 32;
constexpr size_t kHeaderTxgMaxOff = 40;
constexpr size_t kHeaderRecordCountOff = 48;
constexpr size_t kHeaderUsedOff = 52;

constexpr size_t kEckMagicRelOff = 0;
constexpr size_t kEckVersionRelOff = 4;
constexpr size_t kEckSeqRelOff = 8;
constexpr size_t kEckCrcRelOff = 16;
constexpr size_t kEckNextRelOff = 24;

constexpr size_t kAnchorMagicOff = 0;
constexpr size_t kAnchorVersionOff = 4;
constexpr size_t kAnchorGenerationOff = 8;
constexpr size_t kAnchorHeadOff = 16;
constexpr size_t kAnchorTailOff = 24;
constexpr size_t kAnchorHeadSeqOff = 32;
constexpr size_t kAnchorNextRecSeqOff = 40;
constexpr size_t kAnchorSyncedTxgOff = 48;
constexpr size_t kAnchorCrcOff = 56;

size_t eckOffset(const ZilConfig& config) {
  return static_cast<size_t>(config.block_size) - kEckFooterBytes;
}

void writeHeaderFields(uint8_t* block, uint32_t block_size, uint64_t addr,
                       uint64_t generation, uint64_t txg_min, uint64_t txg_max,
                       uint32_t record_count, uint32_t used_bytes) {
  putU32(block + kHeaderMagicOff, kLwbMagic);
  putU16(block + kHeaderVersionOff, static_cast<uint16_t>(kWireVersion));
  putU32(block + kHeaderBlockSizeOff, block_size);
  putU64(block + kHeaderSelfAddrOff, addr);
  putU64(block + kHeaderGenerationOff, generation);
  putU64(block + kHeaderTxgMinOff, txg_min);
  putU64(block + kHeaderTxgMaxOff, txg_max);
  putU32(block + kHeaderRecordCountOff, record_count);
  putU32(block + kHeaderUsedOff, used_bytes);
}

void writeEckFields(uint8_t* block, size_t eck_off, uint64_t seq,
                    uint64_t next_addr, uint32_t checksum) {
  putU32(block + eck_off + kEckMagicRelOff, kEckMagic);
  putU16(block + eck_off + kEckVersionRelOff,
         static_cast<uint16_t>(kWireVersion));
  putU64(block + eck_off + kEckSeqRelOff, seq);
  putU32(block + eck_off + kEckCrcRelOff, checksum);
  putU64(block + eck_off + kEckNextRelOff, next_addr);
}

void sealBlockBuffer(std::vector<uint8_t>& block, const ZilConfig& config,
                     uint64_t addr, uint64_t generation, uint64_t seq,
                     uint64_t next_addr, uint32_t record_count,
                     uint32_t used_bytes, uint64_t txg_min, uint64_t txg_max) {
  const size_t eck_off = eckOffset(config);
  writeHeaderFields(block.data(), config.block_size, addr, generation,
                    txg_min, txg_max, record_count, used_bytes);
  writeEckFields(block.data(), eck_off, seq, next_addr, 0);
  const uint32_t checksum = crc32BlockWithCrcFieldZeroed(
      block.data(), block.size(), eck_off + kEckCrcRelOff);
  putU32(block.data() + eck_off + kEckCrcRelOff, checksum);
}

// Rewrite the ECK of an already-sealed block so that its next pointer is
// terminal and its checksum matches. Used by precise tail truncation.
void patchEckTerminal(std::vector<uint8_t>& block, const ZilConfig& config) {
  const size_t eck_off = eckOffset(config);
  putU64(block.data() + eck_off + kEckNextRelOff, kInvalidAddr);
  const uint32_t checksum = crc32BlockWithCrcFieldZeroed(
      block.data(), block.size(), eck_off + kEckCrcRelOff);
  putU32(block.data() + eck_off + kEckCrcRelOff, checksum);
}

bool loadAnchorFromDevice(const IBlockDevice& device, const ZilConfig& config,
                         AnchorInfo& out) {
  std::vector<uint8_t> buffer(static_cast<size_t>(config.block_size), 0);
  device.readBytes(kAnchorBlockAddr * static_cast<uint64_t>(config.block_size),
                   buffer.data(), buffer.size());
  return decodeAnchorBlock(config, buffer.data(), buffer.size(), out);
}

// ---- bounded record serialization -----------------------------------------

class RecordWriter {
 public:
  void u8(uint8_t value) { out_.push_back(value); }
  void u16(uint16_t value) {
    const size_t pos = out_.size();
    out_.resize(pos + 2);
    putU16(out_.data() + pos, value);
  }
  void u32(uint32_t value) {
    const size_t pos = out_.size();
    out_.resize(pos + 4);
    putU32(out_.data() + pos, value);
  }
  void u64(uint64_t value) {
    const size_t pos = out_.size();
    out_.resize(pos + 8);
    putU64(out_.data() + pos, value);
  }
  void bytes(const uint8_t* data, size_t length) {
    out_.insert(out_.end(), data, data + length);
  }
  void blob(const std::vector<uint8_t>& value) {
    u32(static_cast<uint32_t>(value.size()));
    bytes(value.data(), value.size());
  }
  void string(const std::string& value) {
    u32(static_cast<uint32_t>(value.size()));
    bytes(reinterpret_cast<const uint8_t*>(value.data()), value.size());
  }
  std::vector<uint8_t> take() { return std::move(out_); }

 private:
  std::vector<uint8_t> out_;
};

class RecordReader {
 public:
  RecordReader(const uint8_t* data, size_t length) : data_(data), length_(length) {}

  uint8_t u8() {
    require(1);
    return data_[position_++];
  }
  uint16_t u16() {
    require(2);
    const uint16_t value = getU16(data_ + position_);
    position_ += 2;
    return value;
  }
  uint32_t u32() {
    require(4);
    const uint32_t value = getU32(data_ + position_);
    position_ += 4;
    return value;
  }
  uint64_t u64() {
    require(8);
    const uint64_t value = getU64(data_ + position_);
    position_ += 8;
    return value;
  }
  std::vector<uint8_t> blob() {
    const uint32_t length = u32();
    require(static_cast<size_t>(length));
    std::vector<uint8_t> value(data_ + position_,
                               data_ + position_ + static_cast<size_t>(length));
    position_ += static_cast<size_t>(length);
    return value;
  }
  std::string string() {
    const std::vector<uint8_t> value = blob();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
  }

 private:
  void require(size_t extra) const {
    if (position_ + extra > length_) {
      throw CodecException("truncated itx record");
    }
  }

  const uint8_t* data_;
  size_t length_;
  size_t position_ = 0;
};

std::vector<uint8_t> encodeRecordPayload(const ItxRecord& record) {
  RecordWriter writer;
  writer.u8(static_cast<uint8_t>(record.type));
  writer.u8(static_cast<uint8_t>(record.write_route));
  writer.u8(0);
  writer.u8(0);  // reserved flags
  writer.u64(record.txg);
  writer.u64(record.rec_seq);
  writer.u64(record.object_id);
  writer.string(record.path);

  switch (record.type) {
    case ItxType::TX_CREATE:
      writer.u32(record.create_mode);
      break;
    case ItxType::TX_WRITE:
      writer.u64(record.write_offset);
      if (record.write_route == WriteRoute::WR_INDIRECT) {
        writer.u64(record.indirect_addr);
        writer.u64(record.indirect_len);
        writer.u32(record.indirect_crc);
      } else {
        writer.blob(record.write_data);
      }
      break;
    case ItxType::TX_TRUNCATE:
      writer.u64(record.truncate_size);
      break;
    case ItxType::TX_RENAME:
      writer.string(record.rename_new_path);
      break;
    case ItxType::TX_UNLINK:
      break;
    case ItxType::TX_SETATTR:
      writer.u32(record.attrs.valid_mask);
      writer.u32(record.attrs.mode);
      writer.u32(record.attrs.uid);
      writer.u32(record.attrs.gid);
      writer.u64(record.attrs.size);
      break;
  }
  return writer.take();
}

// Frame a record as u32 payload length followed by the payload.
std::vector<uint8_t> frameRecord(const ItxRecord& record) {
  std::vector<uint8_t> payload = encodeRecordPayload(record);
  std::vector<uint8_t> frame;
  frame.resize(4 + payload.size());
  putU32(frame.data(), static_cast<uint32_t>(payload.size()));
  std::memcpy(frame.data() + 4, payload.data(), payload.size());
  return frame;
}

ItxRecord decodeRecordPayload(const uint8_t* data, size_t length) {
  RecordReader reader(data, length);
  ItxRecord record;

  const uint8_t type_byte = reader.u8();
  if (type_byte < static_cast<uint8_t>(ItxType::TX_CREATE) ||
      type_byte > static_cast<uint8_t>(ItxType::TX_SETATTR)) {
    throw CodecException("unknown itx type");
  }
  record.type = static_cast<ItxType>(type_byte);

  const uint8_t route_byte = reader.u8();
  if (route_byte > static_cast<uint8_t>(WriteRoute::WR_INDIRECT)) {
    throw CodecException("unknown write route");
  }
  record.write_route = static_cast<WriteRoute>(route_byte);
  reader.u8();
  reader.u8();

  record.txg = reader.u64();
  record.rec_seq = reader.u64();
  record.object_id = reader.u64();
  record.path = reader.string();

  switch (record.type) {
    case ItxType::TX_CREATE:
      record.create_mode = reader.u32();
      break;
    case ItxType::TX_WRITE:
      record.write_offset = reader.u64();
      if (record.write_route == WriteRoute::WR_INDIRECT) {
        record.indirect_addr = reader.u64();
        record.indirect_len = reader.u64();
        record.indirect_crc = reader.u32();
      } else {
        record.write_data = reader.blob();
      }
      break;
    case ItxType::TX_TRUNCATE:
      record.truncate_size = reader.u64();
      break;
    case ItxType::TX_RENAME:
      record.rename_new_path = reader.string();
      break;
    case ItxType::TX_UNLINK:
      break;
    case ItxType::TX_SETATTR:
      record.attrs.valid_mask = reader.u32();
      record.attrs.mode = reader.u32();
      record.attrs.uid = reader.u32();
      record.attrs.gid = reader.u32();
      record.attrs.size = reader.u64();
      break;
  }
  return record;
}

std::vector<std::vector<ItxRecord>> packRecords(const ZilConfig& config,
                                                 const std::vector<ItxRecord>& records) {
  std::vector<std::vector<ItxRecord>> chunks;
  std::vector<ItxRecord> current;
  size_t used = 0;
  const size_t capacity = config.record_capacity();

  for (const ItxRecord& record : records) {
    const std::vector<uint8_t> frame = frameRecord(record);
    if (frame.size() > capacity) {
      throw CodecException("itx record exceeds lwb record capacity");
    }
    if (!current.empty() && used + frame.size() > capacity) {
      chunks.push_back(std::move(current));
      current.clear();
      used = 0;
    }
    current.push_back(record);
    used += frame.size();
  }
  if (!current.empty()) {
    chunks.push_back(std::move(current));
  }
  return chunks;
}

}  // namespace

// ---- CRC ------------------------------------------------------------------

uint32_t crc32Ieee(const uint8_t* data, size_t length) {
  (void)crc_table_initialized;
  return crc32Update(0xFFFFFFFFu, data, length) ^ 0xFFFFFFFFu;
}

// ---- ZilConfig ------------------------------------------------------------

bool ZilConfig::valid() const {
  return block_size >= kChainHeaderBytes + kEckFooterBytes + 256u;
}

size_t ZilConfig::record_capacity() const {
  return static_cast<size_t>(block_size) - kChainHeaderBytes - kEckFooterBytes;
}

// ---- MemoryBlockDevice ----------------------------------------------------

MemoryBlockDevice::MemoryBlockDevice(uint64_t byte_size)
    : storage_(static_cast<size_t>(byte_size)) {}

uint64_t MemoryBlockDevice::byteSize() const {
  return static_cast<uint64_t>(storage_.size());
}

void MemoryBlockDevice::readBytes(uint64_t offset, uint8_t* destination,
                                 size_t length) const {
  if (offset > storage_.size() || length > storage_.size() - offset) {
    throw DeviceException("SLOG read out of range");
  }
  std::memcpy(destination, storage_.data() + static_cast<size_t>(offset), length);
}

void MemoryBlockDevice::writeBytes(uint64_t offset, const uint8_t* source,
                                   size_t length) {
  if (offset > storage_.size() || length > storage_.size() - offset) {
    throw DeviceException("SLOG write out of range");
  }
  std::memcpy(storage_.data() + static_cast<size_t>(offset), source, length);
}

void MemoryBlockDevice::flush() {}

const std::vector<uint8_t>& MemoryBlockDevice::storage() const {
  return storage_;
}

void MemoryBlockDevice::setByte(uint64_t offset, uint8_t value) {
  if (offset >= storage_.size()) {
    throw DeviceException("setByte offset out of range");
  }
  storage_[static_cast<size_t>(offset)] = value;
}

// ---- MemoryDataStore ------------------------------------------------------

MemoryDataStore::MemoryDataStore(uint64_t initial_capacity)
    : storage_(static_cast<size_t>(initial_capacity)) {}

uint64_t MemoryDataStore::appendData(const uint8_t* data, size_t length,
                                     uint32_t& checksum) {
  const uint64_t address = static_cast<uint64_t>(storage_.size());
  storage_.insert(storage_.end(), data, data + length);
  checksum = crc32Ieee(data, length);
  return address;
}

std::vector<uint8_t> MemoryDataStore::readData(uint64_t address, size_t length,
                                               uint32_t expected_checksum) {
  if (address > storage_.size() || length > storage_.size() - address) {
    throw DeviceException("indirect data read out of range");
  }
  const size_t start = static_cast<size_t>(address);
  std::vector<uint8_t> payload(storage_.begin() + start,
                               storage_.begin() + start + length);
  if (crc32Ieee(payload.data(), payload.size()) != expected_checksum) {
    throw CodecException("WR_INDIRECT data checksum mismatch");
  }
  return payload;
}

uint64_t MemoryDataStore::size() const {
  return static_cast<uint64_t>(storage_.size());
}

// ---- block / anchor codecs ------------------------------------------------

std::vector<uint8_t> encodeLogBlock(const ZilConfig& config,
                                     const EncodeBlockInput& input) {
  if (!config.valid()) {
    throw CodecException("invalid ZilConfig block_size");
  }
  std::vector<uint8_t> block(static_cast<size_t>(config.block_size), 0);
  const size_t capacity = config.record_capacity();
  size_t cursor = kChainHeaderBytes;
  uint64_t txg_min = 0;
  uint64_t txg_max = 0;
  uint32_t record_count = 0;

  for (const ItxRecord& record : input.records) {
    const std::vector<uint8_t> frame = frameRecord(record);
    if (cursor - kChainHeaderBytes + frame.size() > capacity) {
      throw CodecException("lwb record area overflow");
    }
    std::memcpy(block.data() + cursor, frame.data(), frame.size());
    cursor += frame.size();
    ++record_count;
    if (record_count == 1u) {
      txg_min = record.txg;
      txg_max = record.txg;
    } else {
      txg_min = std::min(txg_min, record.txg);
      txg_max = std::max(txg_max, record.txg);
    }
  }

  const uint32_t used_bytes =
      static_cast<uint32_t>(cursor - kChainHeaderBytes);
  sealBlockBuffer(block, config, input.addr, input.generation, input.zl_seq,
                  input.next_addr, record_count, used_bytes, txg_min, txg_max);
  return block;
}

LogBlockInfo decodeLogBlock(const ZilConfig& config, uint64_t addr,
                            const uint8_t* block, size_t length) {
  if (length != static_cast<size_t>(config.block_size)) {
    throw CodecException("lwb block length does not match config");
  }
  if (getU32(block + kHeaderMagicOff) != kLwbMagic) {
    throw CodecException("bad lwb header magic");
  }
  const size_t eck_off = eckOffset(config);
  if (getU32(block + eck_off + kEckMagicRelOff) != kEckMagic) {
    throw CodecException("bad zio_eck magic");
  }

  LogBlockInfo info;
  info.addr = addr;
  info.generation = getU64(block + kHeaderGenerationOff);
  info.txg_min = getU64(block + kHeaderTxgMinOff);
  info.txg_max = getU64(block + kHeaderTxgMaxOff);
  info.record_count = getU32(block + kHeaderRecordCountOff);
  info.used_bytes = getU32(block + kHeaderUsedOff);
  info.eck.magic = getU32(block + eck_off + kEckMagicRelOff);
  info.eck.version = getU16(block + eck_off + kEckVersionRelOff);
  info.eck.zl_seq = getU64(block + eck_off + kEckSeqRelOff);
  info.eck.checksum = getU32(block + eck_off + kEckCrcRelOff);
  info.eck.next_addr = getU64(block + eck_off + kEckNextRelOff);

  const size_t record_start = kChainHeaderBytes;
  const size_t used = static_cast<size_t>(info.used_bytes);
  if (record_start + used > eck_off) {
    throw CodecException("lwb used_bytes overruns record area");
  }
  size_t offset = 0;
  for (uint32_t i = 0; i < info.record_count; ++i) {
    if (offset + 4u > used) {
      throw CodecException("truncated record length prefix");
    }
    const uint32_t payload_length = getU32(block + record_start + offset);
    offset += 4;
    if (static_cast<size_t>(payload_length) > used - offset) {
      throw CodecException("record payload exceeds block used area");
    }
    ItxRecord record = decodeRecordPayload(block + record_start + offset,
                                           static_cast<size_t>(payload_length));
    info.records.push_back(std::move(record));
    offset += static_cast<size_t>(payload_length);
  }
  if (offset != used) {
    throw CodecException("lwb record framing has trailing bytes");
  }
  info.raw.assign(block, block + length);
  return info;
}

BlockCheck checkLogBlock(const ZilConfig& config, const IBlockDevice& device,
                         uint64_t addr, uint64_t expected_seq,
                         uint64_t expected_generation) {
  BlockCheck result;
  std::vector<uint8_t> block(static_cast<size_t>(config.block_size), 0);
  const uint64_t offset = addr * static_cast<uint64_t>(config.block_size);
  device.readBytes(offset, block.data(), block.size());

  bool all_zero = true;
  for (uint8_t byte : block) {
    if (byte != 0) {
      all_zero = false;
      break;
    }
  }
  const size_t eck_off = eckOffset(config);
  if (all_zero) {
    result.fault = ChainFault::BlankPreallocatedSlot;
    return result;
  }

  const uint32_t header_magic = getU32(block.data() + kHeaderMagicOff);
  const uint32_t eck_magic = getU32(block.data() + eck_off + kEckMagicRelOff);
  result.found_seq = getU64(block.data() + eck_off + kEckSeqRelOff);
  if (header_magic != kLwbMagic || eck_magic != kEckMagic) {
    result.fault = ChainFault::BadMagic;
    return result;
  }

  const uint32_t stored_crc = getU32(block.data() + eck_off + kEckCrcRelOff);
  const uint32_t calculated_crc = crc32BlockWithCrcFieldZeroed(
      block.data(), block.size(), eck_off + kEckCrcRelOff);
  if (calculated_crc != stored_crc) {
    result.fault = ChainFault::BadChecksum;
    return result;
  }

  if (result.found_seq != expected_seq) {
    result.fault = ChainFault::SeqDiscontinuity;
    return result;
  }

  const uint64_t generation = getU64(block.data() + kHeaderGenerationOff);
  if (generation != expected_generation) {
    result.fault = ChainFault::GenerationMismatch;
    return result;
  }

  const uint64_t self_addr = getU64(block.data() + kHeaderSelfAddrOff);
  if (self_addr != addr) {
    result.fault = ChainFault::SelfAddrMismatch;
    return result;
  }

  try {
    result.block = decodeLogBlock(config, addr, block.data(), block.size());
  } catch (const CodecException&) {
    result.fault = ChainFault::MalformedRecords;
    return result;
  }
  result.fault = ChainFault::None;
  return result;
}

std::vector<uint8_t> encodeAnchorBlock(const ZilConfig& config,
                                       const AnchorInfo& anchor) {
  std::vector<uint8_t> block(static_cast<size_t>(config.block_size), 0);
  putU32(block.data() + kAnchorMagicOff, kAnchorMagic);
  putU32(block.data() + kAnchorVersionOff, kWireVersion);
  putU64(block.data() + kAnchorGenerationOff, anchor.generation);
  putU64(block.data() + kAnchorHeadOff, anchor.head_addr);
  putU64(block.data() + kAnchorTailOff, anchor.tail_addr);
  putU64(block.data() + kAnchorHeadSeqOff, anchor.head_seq);
  putU64(block.data() + kAnchorNextRecSeqOff, anchor.next_rec_seq);
  putU64(block.data() + kAnchorSyncedTxgOff, anchor.synced_txg);
  putU32(block.data() + kAnchorCrcOff, 0);
  const uint32_t checksum = crc32Ieee(block.data(), block.size());
  putU32(block.data() + kAnchorCrcOff, checksum);
  return block;
}

bool decodeAnchorBlock(const ZilConfig& config, const uint8_t* block,
                       size_t length, AnchorInfo& out) {
  if (length != static_cast<size_t>(config.block_size)) {
    return false;
  }
  if (getU32(block + kAnchorMagicOff) != kAnchorMagic) {
    return false;
  }
  const uint32_t stored_crc = getU32(block + kAnchorCrcOff);
  const uint32_t calculated_crc =
      crc32BlockWithCrcFieldZeroed(block, length, kAnchorCrcOff);
  if (calculated_crc != stored_crc) {
    return false;
  }
  out.generation = getU64(block + kAnchorGenerationOff);
  out.head_addr = getU64(block + kAnchorHeadOff);
  out.tail_addr = getU64(block + kAnchorTailOff);
  out.head_seq = getU64(block + kAnchorHeadSeqOff);
  out.next_rec_seq = getU64(block + kAnchorNextRecSeqOff);
  out.synced_txg = getU64(block + kAnchorSyncedTxgOff);
  return true;
}

// ---- path normalization ---------------------------------------------------

std::string normalizePath(std::string path) {
  if (path.empty()) {
    throw ZilException("normalizePath: empty path");
  }
  if (path[0] != '/') {
    path.insert(path.begin(), '/');
  }
  std::vector<std::string> parts;
  size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') {
      ++i;
    }
    size_t begin = i;
    while (i < path.size() && path[i] != '/') {
      ++i;
    }
    if (i > begin) {
      const std::string segment = path.substr(begin, i - begin);
      if (segment == ".") {
        continue;
      }
      if (segment == "..") {
        if (!parts.empty()) {
          parts.pop_back();
        }
      } else {
        parts.push_back(segment);
      }
    }
  }
  std::string normalized = "/";
  for (const std::string& part : parts) {
    normalized += part;
    normalized.push_back('/');
  }
  if (normalized.size() > 1) {
    normalized.pop_back();
  }
  return normalized;
}

// ---- SimulatedFileSystem --------------------------------------------------

uint64_t SimulatedFileSystem::allocateObjectId() {
  return next_object_id_++;
}

const SimulatedFileSystem::Entry& SimulatedFileSystem::requireEntry(
    const std::string& path) const {
  const std::string normalized = normalizePath(path);
  auto it = entries_.find(normalized);
  if (it == entries_.end()) {
    throw ZilException("main pool: no such file: " + normalized);
  }
  return it->second;
}

SimulatedFileSystem::Entry& SimulatedFileSystem::requireEntryMutable(
    const std::string& path) {
  const std::string normalized = normalizePath(path);
  auto it = entries_.find(normalized);
  if (it == entries_.end()) {
    throw ZilException("main pool: no such file: " + normalized);
  }
  return it->second;
}

void SimulatedFileSystem::apply(const ItxRecord& record) {
  const std::string path = normalizePath(record.path);

  switch (record.type) {
    case ItxType::TX_CREATE: {
      auto it = entries_.find(path);
      if (it != entries_.end()) {
        if (record.object_id != 0 && it->second.object_id != record.object_id) {
          throw ZilException("TX_CREATE idempotency conflict at " + path);
        }
        it->second.mode = record.create_mode;
        return;
      }
      Entry entry;
      entry.object_id =
          record.object_id != 0 ? record.object_id : allocateObjectId();
      entry.mode = record.create_mode;
      entries_.emplace(path, std::move(entry));
      return;
    }

    case ItxType::TX_WRITE: {
      if (record.write_route == WriteRoute::WR_INDIRECT) {
        throw CodecException("WR_INDIRECT record must be resolved by Replayer");
      }
      auto it = entries_.find(path);
      if (it == entries_.end()) {
        Entry entry;
        entry.object_id =
            record.object_id != 0 ? record.object_id : allocateObjectId();
        it = entries_.emplace(path, std::move(entry)).first;
      }
      Entry& entry = it->second;
      const uint64_t end = record.write_offset +
                           static_cast<uint64_t>(record.write_data.size());
      if (end > entry.data.size()) {
        entry.data.resize(static_cast<size_t>(end), 0);
      }
      if (!record.write_data.empty()) {
        std::memcpy(entry.data.data() + static_cast<size_t>(record.write_offset),
                    record.write_data.data(), record.write_data.size());
      }
      entry.size = std::max(entry.size, end);
      return;
    }

    case ItxType::TX_TRUNCATE: {
      Entry& entry = requireEntryMutable(path);
      entry.data.resize(static_cast<size_t>(record.truncate_size), 0);
      entry.size = record.truncate_size;
      return;
    }

    case ItxType::TX_RENAME: {
      const std::string destination = normalizePath(record.rename_new_path);
      auto source = entries_.find(path);
      if (source == entries_.end()) {
        auto target = entries_.find(destination);
        if (target != entries_.end() &&
            (record.object_id == 0 || target->second.object_id == record.object_id)) {
          return;  // already renamed: duplicate replay is a no-op
        }
        throw ZilException("TX_RENAME source missing: " + path);
      }
      Entry moved = std::move(source->second);
      entries_.erase(source);
      entries_[destination] = std::move(moved);  // POSIX rename replaces target
      return;
    }

    case ItxType::TX_UNLINK:
      entries_.erase(path);  // unlink is idempotent during replay
      return;

    case ItxType::TX_SETATTR: {
      Entry& entry = requireEntryMutable(path);
      const FileAttrs& attrs = record.attrs;
      if ((attrs.valid_mask & kAttrMode) != 0) {
        entry.mode = attrs.mode;
      }
      if ((attrs.valid_mask & kAttrUid) != 0) {
        entry.uid = attrs.uid;
      }
      if ((attrs.valid_mask & kAttrGid) != 0) {
        entry.gid = attrs.gid;
      }
      if ((attrs.valid_mask & kAttrSize) != 0) {
        entry.data.resize(static_cast<size_t>(attrs.size), 0);
        entry.size = attrs.size;
      }
      return;
    }
  }
  throw CodecException("unknown itx type during apply");
}

bool SimulatedFileSystem::exists(const std::string& path) const {
  return entries_.find(normalizePath(path)) != entries_.end();
}

uint64_t SimulatedFileSystem::objectId(const std::string& path) const {
  return requireEntry(path).object_id;
}

uint64_t SimulatedFileSystem::fileSize(const std::string& path) const {
  return requireEntry(path).size;
}

uint32_t SimulatedFileSystem::fileMode(const std::string& path) const {
  return requireEntry(path).mode;
}

uint32_t SimulatedFileSystem::fileUid(const std::string& path) const {
  return requireEntry(path).uid;
}

uint32_t SimulatedFileSystem::fileGid(const std::string& path) const {
  return requireEntry(path).gid;
}

std::vector<uint8_t> SimulatedFileSystem::readFile(const std::string& path) const {
  return requireEntry(path).data;
}

size_t SimulatedFileSystem::fileCount() const {
  return entries_.size();
}

uint64_t SimulatedFileSystem::stateChecksum() const {
  RecordWriter writer;
  writer.u64(static_cast<uint64_t>(entries_.size()));
  for (const auto& [path, entry] : entries_) {
    writer.string(path);
    writer.u64(entry.object_id);
    writer.u32(entry.mode);
    writer.u32(entry.uid);
    writer.u32(entry.gid);
    writer.u64(entry.size);
    writer.blob(entry.data);
  }
  const std::vector<uint8_t> canonical = writer.take();
  return static_cast<uint64_t>(crc32Ieee(canonical.data(), canonical.size()));
}

void SimulatedFileSystem::clear() {
  entries_.clear();
  next_object_id_ = 1;
}

// ---- Replayer -------------------------------------------------------------

Replayer::Replayer(IReplayTarget& target, IDataStore* data_store)
    : target_(target), data_store_(data_store) {}

uint64_t Replayer::dedupKey(uint64_t txg, uint64_t rec_seq) {
  uint64_t hash = txg * 0x9E3779B97F4A7C15ULL ^
                  (rec_seq + 0x9E3779B97F4A7C15ULL + (txg << 6) + (txg >> 2));
  hash = (hash ^ (hash >> 30)) * 0xBF58476D1CE4E5B9ULL;
  hash = (hash ^ (hash >> 27)) * 0x94D049BB133111EBULL;
  return hash ^ (hash >> 31);
}

void Replayer::applyOne(const ItxRecord& record, ReplayReport& report) {
  if (record.type == ItxType::TX_WRITE &&
      record.write_route == WriteRoute::WR_INDIRECT) {
    if (data_store_ == nullptr) {
      throw CodecException("WR_INDIRECT replay requires an IDataStore");
    }
    std::vector<uint8_t> payload = data_store_->readData(
        record.indirect_addr, static_cast<size_t>(record.indirect_len),
        record.indirect_crc);
    ItxRecord resolved = record;
    resolved.write_route = WriteRoute::WR_COPIED;
    resolved.write_data = std::move(payload);
    ++report.indirect_resolved;
    target_.apply(resolved);
    return;
  }
  target_.apply(record);
}

ReplayReport Replayer::replay(const std::vector<ItxRecord>& records,
                              uint64_t synced_txg) {
  ReplayReport report;
  for (const ItxRecord& record : records) {
    ++report.seen;
    if (record.txg <= synced_txg) {
      ++report.skipped_synced;
      continue;
    }
    const uint64_t key = dedupKey(record.txg, record.rec_seq);
    if (std::find(seen_keys_.begin(), seen_keys_.end(), key) != seen_keys_.end()) {
      ++report.dedup_skipped;
      continue;
    }
    seen_keys_.push_back(key);
    applyOne(record, report);
    ++report.applied;
  }
  return report;
}

ReplayReport Replayer::applyUpTo(const std::vector<ItxRecord>& records,
                                 uint64_t max_txg) {
  ReplayReport report;
  for (const ItxRecord& record : records) {
    ++report.seen;
    if (record.txg > max_txg) {
      continue;
    }
    const uint64_t key = dedupKey(record.txg, record.rec_seq);
    if (std::find(seen_keys_.begin(), seen_keys_.end(), key) != seen_keys_.end()) {
      ++report.dedup_skipped;
      continue;
    }
    seen_keys_.push_back(key);
    applyOne(record, report);
    ++report.applied;
  }
  return report;
}

ReplayReport Replayer::replayLog(ZilLog& log, uint64_t synced_txg) {
  return replay(log.durableRecords(), synced_txg);
}

void Replayer::resetDedup() {
  seen_keys_.clear();
}

// ---- ZilLog ---------------------------------------------------------------

ZilLog::ZilLog(IBlockDevice& slog, IDataStore* data_store, ZilConfig config)
    : device_(slog),
      data_store_(data_store),
      config_(config),
      anchor_buffer_(static_cast<size_t>(config.block_size), 0) {
  if (!config_.valid()) {
    throw ZilException("ZilConfig.block_size is too small");
  }
  AnchorInfo loaded;
  anchor_present_ = loadAnchorFromDevice(device_, config_, loaded);
  anchor_ = anchor_present_ ? loaded : AnchorInfo{};
  initFreshBlock(current_, kFirstLwbAddr, 1);
  bump_addr_ = kFirstLwbAddr + 1;
}

const ZilConfig& ZilLog::config() const noexcept {
  return config_;
}

uint64_t ZilLog::generation() const {
  return anchor_.generation;
}

uint64_t ZilLog::syncedTxg() const {
  return anchor_.synced_txg;
}

bool ZilLog::anchorPresent() const {
  return anchor_present_;
}

uint64_t ZilLog::headAddr() const {
  return anchor_.head_addr;
}

uint64_t ZilLog::tailAddr() const {
  return anchor_.tail_addr;
}

uint64_t ZilLog::nextRecordSeq() const {
  return anchor_.next_rec_seq;
}

IBlockDevice& ZilLog::device() noexcept {
  return device_;
}

AnchorInfo ZilLog::readAnchor() const {
  AnchorInfo loaded;
  if (loadAnchorFromDevice(device_, config_, loaded)) {
    return loaded;
  }
  return AnchorInfo{};
}

void ZilLog::writeAnchor() {
  anchor_buffer_ = encodeAnchorBlock(config_, anchor_);
  device_.writeBytes(kAnchorBlockAddr * static_cast<uint64_t>(config_.block_size),
                     anchor_buffer_.data(), anchor_buffer_.size());
  device_.flush();
}

uint64_t ZilLog::allocateAddr() {
  if (!free_addrs_.empty()) {
    const uint64_t address = free_addrs_.back();
    free_addrs_.pop_back();
    return address;
  }
  const uint64_t device_blocks =
      device_.byteSize() / static_cast<uint64_t>(config_.block_size);
  if (bump_addr_ >= device_blocks) {
    throw DeviceException("SLOG log block region exhausted");
  }
  const uint64_t address = bump_addr_;
  ++bump_addr_;
  return address;
}

void ZilLog::initFreshBlock(OpenBlock& block, uint64_t addr, uint64_t seq) {
  block.buffer.assign(static_cast<size_t>(config_.block_size), 0);
  block.addr = addr;
  block.seq = seq;
  block.generation = anchor_.generation;
  block.used = 0;
  block.count = 0;
  block.txg_min = 0;
  block.txg_max = 0;
  block.dirty = false;
}

void ZilLog::sealBlock(OpenBlock& block, uint64_t next_addr) const {
  const uint64_t txg_min = block.count == 0u ? 0 : block.txg_min;
  const uint64_t txg_max = block.count == 0u ? 0 : block.txg_max;
  sealBlockBuffer(block.buffer, config_, block.addr, block.generation,
                  block.seq, next_addr, block.count, block.used, txg_min,
                  txg_max);
}

void ZilLog::writeBlock(const OpenBlock& block) const {
  device_.writeBytes(block.addr * static_cast<uint64_t>(config_.block_size),
                     block.buffer.data(), block.buffer.size());
  device_.flush();
}

void ZilLog::adoptBlock(const LogBlockInfo& info) {
  current_.buffer = info.raw;
  if (current_.buffer.size() != static_cast<size_t>(config_.block_size)) {
    current_.buffer.resize(static_cast<size_t>(config_.block_size), 0);
  }
  current_.addr = info.addr;
  current_.seq = info.eck.zl_seq;
  current_.generation = info.generation;
  current_.used = info.used_bytes;
  current_.count = info.record_count;
  current_.txg_min = info.txg_min;
  current_.txg_max = info.txg_max;
  current_.dirty = false;
}

void ZilLog::patchTerminalAndWrite(LogBlockInfo& last) {
  patchEckTerminal(last.raw, config_);
  device_.writeBytes(last.addr * static_cast<uint64_t>(config_.block_size),
                     last.raw.data(), last.raw.size());
  device_.flush();
}

ChainScan ZilLog::scan() const {
  ChainScan result;
  AnchorInfo anchor;
  const bool has_anchor = loadAnchorFromDevice(device_, config_, anchor);
  if (!has_anchor) {
    result.generation = 1;
    return result;
  }
  result.generation = anchor.generation;
  if (anchor.head_addr == kInvalidAddr) {
    result.terminal = true;
    return result;
  }

  const uint64_t device_blocks =
      device_.byteSize() / static_cast<uint64_t>(config_.block_size);
  uint64_t address = anchor.head_addr;
  uint64_t expected_seq = anchor.head_seq;
  std::vector<uint64_t> visited;

  while (address != kInvalidAddr) {
    if (address == kAnchorBlockAddr || address >= device_blocks) {
      result.fault = ChainFault::AddressOutOfRange;
      result.fault_addr = address;
      result.expected_seq = expected_seq;
      break;
    }
    if (std::find(visited.begin(), visited.end(), address) != visited.end()) {
      result.fault = ChainFault::AddressOutOfRange;
      result.fault_addr = address;
      result.expected_seq = expected_seq;
      break;
    }
    visited.push_back(address);

    BlockCheck check = checkLogBlock(config_, device_, address, expected_seq,
                                     anchor.generation);
    if (check.fault != ChainFault::None) {
      result.fault = check.fault;
      result.fault_addr = address;
      result.expected_seq = expected_seq;
      result.found_seq = check.found_seq;
      break;
    }

    const uint64_t next_addr = check.block.eck.next_addr;
    result.blocks.push_back(std::move(check.block));
    if (next_addr == kInvalidAddr) {
      result.terminal = true;
      break;
    }
    address = next_addr;
    ++expected_seq;
  }
  return result;
}

RecoveryReport ZilLog::recover() {
  RecoveryReport report;
  ChainScan scan_result = scan();
  report.scan = scan_result;

  const bool has_fault = scan_result.fault != ChainFault::None;
  if (has_fault) {
    report.truncated = true;
    report.truncated_at = scan_result.fault_addr;

    if (!scan_result.blocks.empty()) {
      LogBlockInfo& last = scan_result.blocks.back();
      patchTerminalAndWrite(last);

      anchor_.generation = scan_result.generation;
      anchor_.head_addr = scan_result.blocks.front().addr;
      anchor_.tail_addr = last.addr;
      anchor_.head_seq = scan_result.blocks.front().eck.zl_seq;
      uint64_t next_rec_seq = anchor_.next_rec_seq;
      for (const LogBlockInfo& block : scan_result.blocks) {
        for (const ItxRecord& record : block.records) {
          next_rec_seq = std::max(next_rec_seq, record.rec_seq + 1);
        }
      }
      anchor_.next_rec_seq = next_rec_seq;
      writeAnchor();

      adoptBlock(last);
      bump_addr_ = last.addr + 1;
      free_addrs_.clear();
      if (scan_result.fault_addr != kInvalidAddr) {
        free_addrs_.push_back(scan_result.fault_addr);
      }
      has_last_flushed_ = false;
    } else {
      anchor_.generation = scan_result.generation;
      anchor_.head_addr = kInvalidAddr;
      anchor_.tail_addr = kInvalidAddr;
      anchor_.head_seq = 0;
      writeAnchor();

      initFreshBlock(current_, kFirstLwbAddr, 1);
      bump_addr_ = kFirstLwbAddr + 1;
      free_addrs_.clear();
      if (scan_result.fault_addr != kInvalidAddr) {
        free_addrs_.push_back(scan_result.fault_addr);
      }
      has_last_flushed_ = false;
    }
  } else if (!scan_result.blocks.empty()) {
    LogBlockInfo last = scan_result.blocks.back();
    anchor_.generation = scan_result.generation;
    anchor_.head_addr = scan_result.blocks.front().addr;
    anchor_.tail_addr = last.addr;
    anchor_.head_seq = scan_result.blocks.front().eck.zl_seq;
    uint64_t next_rec_seq = anchor_.next_rec_seq;
    for (const LogBlockInfo& block : scan_result.blocks) {
      for (const ItxRecord& record : block.records) {
        next_rec_seq = std::max(next_rec_seq, record.rec_seq + 1);
      }
    }
    anchor_.next_rec_seq = next_rec_seq;
    writeAnchor();

    adoptBlock(last);
    bump_addr_ = last.addr + 1;
    free_addrs_.clear();
    has_last_flushed_ = false;
  } else {
    anchor_ = AnchorInfo{};
    writeAnchor();
    initFreshBlock(current_, kFirstLwbAddr, 1);
    bump_addr_ = kFirstLwbAddr + 1;
    free_addrs_.clear();
    has_last_flushed_ = false;
  }

  for (const LogBlockInfo& block : report.scan.blocks) {
    for (const ItxRecord& record : block.records) {
      report.records.push_back(record);
    }
  }
  return report;
}

WriteRoute ZilLog::routeFor(size_t data_length) const {
  return data_length <= config_.inline_max_bytes ? WriteRoute::WR_COPIED
                                                 : WriteRoute::WR_INDIRECT;
}

void ZilLog::rolloverIfNeeded(size_t framed_size) {
  const size_t used = static_cast<size_t>(current_.used);
  if (used + framed_size <= config_.record_capacity()) {
    return;
  }
  const uint64_t next_addr = allocateAddr();
  sealBlock(current_, next_addr);
  writeBlock(current_);

  anchor_.tail_addr = current_.addr;
  if (anchor_.head_addr == kInvalidAddr) {
    anchor_.head_addr = current_.addr;
    anchor_.head_seq = current_.seq;
  }
  writeAnchor();

  const uint64_t new_seq = current_.seq + 1;
  initFreshBlock(current_, next_addr, new_seq);
}

void ZilLog::append(ItxRecord record) {
  record.rec_seq = anchor_.next_rec_seq;
  ++anchor_.next_rec_seq;

  if (record.type == ItxType::TX_WRITE) {
    const WriteRoute route = routeFor(record.write_data.size());
    record.write_route = route;
    if (route == WriteRoute::WR_INDIRECT) {
      if (data_store_ == nullptr) {
        throw ZilException("WR_INDIRECT write requires an IDataStore");
      }
      uint32_t checksum = 0;
      const uint64_t indirect_address = data_store_->appendData(
          record.write_data.data(), record.write_data.size(), checksum);
      record.indirect_addr = indirect_address;
      record.indirect_len = static_cast<uint64_t>(record.write_data.size());
      record.indirect_crc = checksum;
    }
  }

  const std::vector<uint8_t> frame = frameRecord(record);
  if (frame.size() > config_.record_capacity()) {
    throw CodecException("itx record exceeds lwb record capacity");
  }
  rolloverIfNeeded(frame.size());

  const size_t destination = kChainHeaderBytes + static_cast<size_t>(current_.used);
  std::memcpy(current_.buffer.data() + destination, frame.data(), frame.size());
  current_.used = static_cast<uint32_t>(current_.used + frame.size());
  ++current_.count;
  if (current_.count == 1u) {
    current_.txg_min = record.txg;
    current_.txg_max = record.txg;
  } else {
    current_.txg_min = std::min(current_.txg_min, record.txg);
    current_.txg_max = std::max(current_.txg_max, record.txg);
  }
  current_.dirty = true;
}

void ZilLog::appendWrite(uint64_t txg, uint64_t object_id, std::string path,
                         uint64_t offset, const std::vector<uint8_t>& data) {
  ItxRecord record;
  record.txg = txg;
  record.object_id = object_id;
  record.type = ItxType::TX_WRITE;
  record.path = normalizePath(std::move(path));
  record.write_offset = offset;
  record.write_data = data;
  append(std::move(record));
}

void ZilLog::flush() {
  if (current_.count == 0u || !current_.dirty) {
    return;
  }
  const uint64_t next_addr = allocateAddr();
  sealBlock(current_, next_addr);
  writeBlock(current_);

  has_last_flushed_ = true;
  last_flushed_addr_ = current_.addr;
  last_flushed_buffer_ = current_.buffer;

  anchor_.tail_addr = current_.addr;
  if (anchor_.head_addr == kInvalidAddr) {
    anchor_.head_addr = current_.addr;
    anchor_.head_seq = current_.seq;
  }
  writeAnchor();

  const uint64_t new_seq = current_.seq + 1;
  initFreshBlock(current_, next_addr, new_seq);
}

void ZilLog::close() {
  if (current_.count > 0u && current_.dirty) {
    sealBlock(current_, kInvalidAddr);
    writeBlock(current_);
    anchor_.tail_addr = current_.addr;
    if (anchor_.head_addr == kInvalidAddr) {
      anchor_.head_addr = current_.addr;
      anchor_.head_seq = current_.seq;
    }
    writeAnchor();
    current_.dirty = false;
    has_last_flushed_ = false;
    return;
  }

  if (current_.count == 0u && has_last_flushed_) {
    patchEckTerminal(last_flushed_buffer_, config_);
    device_.writeBytes(
        last_flushed_addr_ * static_cast<uint64_t>(config_.block_size),
        last_flushed_buffer_.data(), last_flushed_buffer_.size());
    device_.flush();
    anchor_.tail_addr = last_flushed_addr_;
    if (anchor_.head_addr == kInvalidAddr) {
      anchor_.head_addr = last_flushed_addr_;
      anchor_.head_seq = 1;
    }
    writeAnchor();
    has_last_flushed_ = false;
  }
}

void ZilLog::markSyncedTxg(uint64_t txg) {
  anchor_.synced_txg = txg;
  writeAnchor();
}

uint64_t ZilLog::reclaimUpTo(uint64_t synced_txg) {
  close();

  const ChainScan scanned = scan();
  std::vector<ItxRecord> all_records;
  for (const LogBlockInfo& block : scanned.blocks) {
    for (const ItxRecord& record : block.records) {
      all_records.push_back(record);
    }
  }

  std::vector<ItxRecord> kept;
  uint64_t reclaimed = 0;
  for (ItxRecord& record : all_records) {
    if (record.txg <= synced_txg) {
      ++reclaimed;
    } else {
      kept.push_back(std::move(record));
    }
  }

  const std::vector<std::vector<ItxRecord>> chunks = packRecords(config_, kept);
  free_addrs_.clear();

  // Compaction starts a new log chain epoch: blocks left from the previous
  // chain generation (e.g. recycled-but-not-overwritten tail extents) must be
  // rejected by generation tagging instead of being accepted through a
  // pre-allocated pointer with renumbered contiguous zl_seq.
  ++anchor_.generation;

  uint64_t address = kFirstLwbAddr;
  uint64_t seq = 1;
  uint32_t last_used = 0;
  uint32_t last_count = 0;
  uint64_t last_txg_min = 0;
  uint64_t last_txg_max = 0;
  std::vector<uint8_t> last_buffer;
  uint64_t last_address = kInvalidAddr;

  for (size_t index = 0; index < chunks.size(); ++index) {
    const uint64_t next_address =
        (index + 1 < chunks.size()) ? address + 1 : kInvalidAddr;
    EncodeBlockInput input;
    input.addr = address;
    input.generation = anchor_.generation;
    input.zl_seq = seq;
    input.next_addr = next_address;
    input.records = chunks[index];
    std::vector<uint8_t> block = encodeLogBlock(config_, input);
    device_.writeBytes(address * static_cast<uint64_t>(config_.block_size),
                       block.data(), block.size());
    device_.flush();

    if (index + 1 == chunks.size()) {
      last_buffer = std::move(block);
      last_address = address;
      last_count = static_cast<uint32_t>(chunks[index].size());
      last_used = 0;
      last_txg_min = 0;
      last_txg_max = 0;
      for (const ItxRecord& record : chunks[index]) {
        last_used += static_cast<uint32_t>(frameRecord(record).size());
        if (last_count == 0u) {
          last_txg_min = record.txg;
          last_txg_max = record.txg;
        } else {
          last_txg_min = std::min(last_txg_min, record.txg);
          last_txg_max = std::max(last_txg_max, record.txg);
        }
      }
    }
    ++address;
    ++seq;
  }

  anchor_.synced_txg = synced_txg;
  if (chunks.empty()) {
    anchor_.head_addr = kInvalidAddr;
    anchor_.tail_addr = kInvalidAddr;
    anchor_.head_seq = 0;
    writeAnchor();
    initFreshBlock(current_, kFirstLwbAddr, 1);
    bump_addr_ = kFirstLwbAddr + 1;
  } else {
    anchor_.head_addr = kFirstLwbAddr;
    anchor_.tail_addr = last_address;
    anchor_.head_seq = 1;
    writeAnchor();

    current_.buffer = std::move(last_buffer);
    current_.addr = last_address;
    current_.seq = seq - 1;
    current_.generation = anchor_.generation;
    current_.used = last_used;
    current_.count = last_count;
    current_.txg_min = last_txg_min;
    current_.txg_max = last_txg_max;
    current_.dirty = false;
    bump_addr_ = last_address + 1;
  }
  has_last_flushed_ = false;
  return reclaimed;
}

std::vector<ItxRecord> ZilLog::durableRecords() const {
  const ChainScan scanned = scan();
  std::vector<ItxRecord> records;
  for (const LogBlockInfo& block : scanned.blocks) {
    for (const ItxRecord& record : block.records) {
      records.push_back(record);
    }
  }
  return records;
}

// ---- ZilEngine ------------------------------------------------------------

ZilEngine::ZilEngine(IBlockDevice& slog, IDataStore& data_store,
                     SimulatedFileSystem& main_pool, ZilConfig config)
    : slog_(slog),
      data_store_(data_store),
      main_pool_(main_pool),
      config_(config),
      log_(std::make_unique<ZilLog>(slog_, &data_store_, config_)) {}

RecoveryReport ZilEngine::openAndRecover() {
  return log_->recover();
}

RecoveryReport ZilEngine::recoverLog() {
  return log_->recover();
}

uint64_t ZilEngine::currentTxg() const {
  return current_txg_;
}

void ZilEngine::setCurrentTxg(uint64_t txg) {
  current_txg_ = txg;
}

void ZilEngine::advanceTxg() {
  ++current_txg_;
}

uint64_t ZilEngine::syncedTxg() const {
  return synced_txg_;
}

uint64_t ZilEngine::oidForPath(const std::string& path) {
  const std::string normalized = normalizePath(path);
  auto it = path_oids_.find(normalized);
  if (it != path_oids_.end()) {
    return it->second;
  }
  const uint64_t oid = next_object_id_++;
  path_oids_.emplace(normalized, oid);
  return oid;
}

ItxRecord ZilEngine::baseRecord(ItxType type, std::string path) const {
  ItxRecord record;
  record.txg = current_txg_;
  record.type = type;
  record.path = normalizePath(std::move(path));
  return record;
}

uint64_t ZilEngine::createFile(const std::string& path, uint32_t mode) {
  const std::string normalized = normalizePath(path);
  const uint64_t object_id = next_object_id_++;
  path_oids_[normalized] = object_id;

  ItxRecord record = baseRecord(ItxType::TX_CREATE, normalized);
  record.object_id = object_id;
  record.create_mode = mode;
  log_->append(std::move(record));
  return object_id;
}

void ZilEngine::writeFile(const std::string& path, uint64_t offset,
                         const std::vector<uint8_t>& data) {
  const std::string normalized = normalizePath(path);
  const uint64_t object_id = oidForPath(normalized);
  ItxRecord record = baseRecord(ItxType::TX_WRITE, normalized);
  record.object_id = object_id;
  record.write_offset = offset;
  record.write_data = data;
  log_->append(std::move(record));
}

void ZilEngine::truncateFile(const std::string& path, uint64_t new_size) {
  const std::string normalized = normalizePath(path);
  const uint64_t object_id = oidForPath(normalized);
  ItxRecord record = baseRecord(ItxType::TX_TRUNCATE, normalized);
  record.object_id = object_id;
  record.truncate_size = new_size;
  log_->append(std::move(record));
}

void ZilEngine::renamePath(const std::string& from, const std::string& to) {
  const std::string source = normalizePath(from);
  const std::string destination = normalizePath(to);
  uint64_t object_id = 0;
  auto it = path_oids_.find(source);
  if (it != path_oids_.end()) {
    object_id = it->second;
    path_oids_.erase(it);
  } else {
    object_id = oidForPath(source);
  }
  path_oids_[destination] = object_id;

  ItxRecord record = baseRecord(ItxType::TX_RENAME, source);
  record.object_id = object_id;
  record.rename_new_path = destination;
  log_->append(std::move(record));
}

void ZilEngine::unlinkPath(const std::string& path) {
  const std::string normalized = normalizePath(path);
  uint64_t object_id = 0;
  auto it = path_oids_.find(normalized);
  if (it != path_oids_.end()) {
    object_id = it->second;
    path_oids_.erase(it);
  }
  ItxRecord record = baseRecord(ItxType::TX_UNLINK, normalized);
  record.object_id = object_id;
  log_->append(std::move(record));
}

void ZilEngine::setAttributes(const std::string& path, const FileAttrs& attrs) {
  const std::string normalized = normalizePath(path);
  const uint64_t object_id = oidForPath(normalized);
  ItxRecord record = baseRecord(ItxType::TX_SETATTR, normalized);
  record.object_id = object_id;
  record.attrs = attrs;
  log_->append(std::move(record));
}

void ZilEngine::commit() {
  log_->flush();
}

ReplayReport ZilEngine::syncMainPool(uint64_t txg, bool reclaim) {
  synced_txg_ = txg;
  log_->markSyncedTxg(txg);
  const std::vector<ItxRecord> records = log_->durableRecords();
  Replayer replayer(main_pool_, &data_store_);
  const ReplayReport report = replayer.applyUpTo(records, txg);
  if (reclaim) {
    log_->reclaimUpTo(txg);
  }
  return report;
}

ReplayReport ZilEngine::replayPending(uint64_t synced_txg) {
  const std::vector<ItxRecord> records = log_->durableRecords();
  Replayer replayer(main_pool_, &data_store_);
  return replayer.replay(records, synced_txg);
}

ReplayReport ZilEngine::recoverAndReplay(uint64_t synced_txg) {
  const RecoveryReport recovery = log_->recover();
  Replayer replayer(main_pool_, &data_store_);
  return replayer.replay(recovery.records, synced_txg);
}

ZilLog& ZilEngine::log() {
  return *log_;
}

SimulatedFileSystem& ZilEngine::mainPool() {
  return main_pool_;
}

IDataStore& ZilEngine::dataStore() {
  return data_store_;
}

}  // namespace zil
