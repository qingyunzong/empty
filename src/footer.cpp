#include "sstable/footer.h"

#include "sstable/byte_utils.h"

namespace sstable {

namespace {

constexpr size_t kMagicOffset = 0;
constexpr size_t kVersionOffset = 8;
constexpr size_t kFooterSizeFieldOffset = 12;
constexpr size_t kTopOffsetOffset = 16;
constexpr size_t kTopSizeOffset = 24;
constexpr size_t kTopCrcOffset = 28;
constexpr size_t kDataCountOffset = 32;
constexpr size_t kPartitionCountOffset = 36;
constexpr size_t kKeyCountOffset = 40;
constexpr size_t kFlagsOffset = 48;
constexpr size_t kFooterCrcOffset = 124;

}  // namespace

std::string Footer::Encode() const {
  std::string encoded(kFooterSize, '\0');
  uint8_t* data = reinterpret_cast<uint8_t*>(encoded.data());

  EncodeFixed64LE(data + kMagicOffset, magic);
  EncodeFixed32LE(data + kVersionOffset, version);
  EncodeFixed32LE(data + kFooterSizeFieldOffset, footer_size);
  EncodeFixed64LE(data + kTopOffsetOffset, top_index_offset);
  EncodeFixed32LE(data + kTopSizeOffset, top_index_size);
  EncodeFixed32LE(data + kTopCrcOffset, top_index_crc32c);
  EncodeFixed32LE(data + kDataCountOffset, data_block_count);
  EncodeFixed32LE(data + kPartitionCountOffset, index_partition_count);
  EncodeFixed64LE(data + kKeyCountOffset, key_count);
  EncodeFixed32LE(data + kFlagsOffset, flags);

  const uint32_t checksum =
      Crc32c(ByteSlice(encoded.data(), kFooterCrcOffset));
  EncodeFixed32LE(data + kFooterCrcOffset, checksum);
  return encoded;
}

Result<Footer> Footer::Decode(ByteSlice footer_bytes) {
  if (footer_bytes.size() != kFooterSize) {
    return Result<Footer>(Status::Corruption("footer has invalid fixed size"));
  }

  const uint8_t* data =
      reinterpret_cast<const uint8_t*>(footer_bytes.data());
  Footer footer;
  footer.magic = DecodeFixed64LE(data + kMagicOffset);
  footer.version = DecodeFixed32LE(data + kVersionOffset);
  footer.footer_size = DecodeFixed32LE(data + kFooterSizeFieldOffset);
  footer.top_index_offset = DecodeFixed64LE(data + kTopOffsetOffset);
  footer.top_index_size = DecodeFixed32LE(data + kTopSizeOffset);
  footer.top_index_crc32c = DecodeFixed32LE(data + kTopCrcOffset);
  footer.data_block_count = DecodeFixed32LE(data + kDataCountOffset);
  footer.index_partition_count =
      DecodeFixed32LE(data + kPartitionCountOffset);
  footer.key_count = DecodeFixed64LE(data + kKeyCountOffset);
  footer.flags = DecodeFixed32LE(data + kFlagsOffset);
  footer.footer_crc32c = DecodeFixed32LE(data + kFooterCrcOffset);

  const uint32_t expected_footer_crc =
      Crc32c(ByteSlice(footer_bytes.data(), kFooterCrcOffset));
  if (expected_footer_crc != footer.footer_crc32c) {
    return Result<Footer>(Status::Corruption("footer CRC32C mismatch"));
  }
  if (footer.magic != kTableMagic) {
    return Result<Footer>(Status::Corruption("invalid SSTable magic"));
  }
  if (footer.version != kTableFormatVersion) {
    return Result<Footer>(Status::Corruption("unsupported SSTable version"));
  }
  if (footer.footer_size != kFooterSize) {
    return Result<Footer>(Status::Corruption("invalid footer size field"));
  }
  return Result<Footer>(footer);
}

std::string BlockHandle::Encode() const {
  std::string encoded;
  encoded.reserve(kEncodedSize);
  AppendFixed64LE(&encoded, offset);
  AppendFixed32LE(&encoded, size);
  AppendFixed32LE(&encoded, crc32c);
  return encoded;
}

Status BlockHandle::Decode(ByteSlice encoded, BlockHandle* handle) {
  if (handle == nullptr) {
    return Status::InvalidArgument("null block handle output");
  }
  if (encoded.size() != kEncodedSize) {
    return Status::Corruption("invalid encoded block handle size");
  }
  const uint8_t* data =
      reinterpret_cast<const uint8_t*>(encoded.data());
  handle->offset = DecodeFixed64LE(data);
  handle->size = DecodeFixed32LE(data + 8);
  handle->crc32c = DecodeFixed32LE(data + 12);
  return Status::Ok();
}

}  // namespace sstable
