#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "sstable/byte_utils.h"
#include "sstable/status.h"

namespace sstable {

// Memory bytes are ASCII "SSTBLK2\0" when encoded as a little-endian u64.
inline constexpr uint64_t kTableMagic = 0x00324b4c42545353ULL;
inline constexpr uint32_t kTableFormatVersion = 1;
inline constexpr size_t kFooterSize = 128;

struct Footer {
  uint64_t magic = kTableMagic;
  uint32_t version = kTableFormatVersion;
  uint32_t footer_size = static_cast<uint32_t>(kFooterSize);
  uint64_t top_index_offset = 0;
  uint32_t top_index_size = 0;
  uint32_t top_index_crc32c = 0;
  uint32_t data_block_count = 0;
  uint32_t index_partition_count = 0;
  uint64_t key_count = 0;
  uint32_t flags = 0;
  uint32_t footer_crc32c = 0;

  std::string Encode() const;
  static Result<Footer> Decode(ByteSlice footer_bytes);
};

struct BlockHandle {
  uint64_t offset = 0;
  uint32_t size = 0;
  uint32_t crc32c = 0;

  static constexpr size_t kEncodedSize = 16;
  std::string Encode() const;
  static Status Decode(ByteSlice encoded, BlockHandle* handle);
};

}  // namespace sstable
