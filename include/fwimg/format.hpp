#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace fwimg {

// Firmware image container ("FWIMAGE1"), version 1.
//
// Every multi-byte field is little endian.  The header is exactly 128 bytes
// and is followed (not necessarily immediately) by a table of fixed-size
// partition descriptors.  All offsets are absolute offsets from the first byte
// of the container.  The container ends exactly at total_size; any byte after
// that point is trailing, unsigned data.

inline constexpr std::array<std::byte, 8> kMagic{
    std::byte{'F'}, std::byte{'W'}, std::byte{'I'}, std::byte{'M'},
    std::byte{'A'}, std::byte{'G'}, std::byte{'E'}, std::byte{'1'}};

inline constexpr std::uint16_t kFormatVersion = 1;
inline constexpr std::uint16_t kHeaderSize = 128;
inline constexpr std::uint32_t kPartitionEntrySize = 56;

// Bounded so that the largest possible table and parsed metadata stay well
// below the 2 MiB per-parser budget.
inline constexpr std::uint32_t kMaxPartitions = 4096;
inline constexpr std::size_t kMaxPartitionTableBytes =
    static_cast<std::size_t>(kMaxPartitions) * kPartitionEntrySize;

namespace header {
inline constexpr std::uint64_t kMagic = 0x00;
inline constexpr std::uint64_t kFormatVersion = 0x08;
inline constexpr std::uint64_t kHeaderSize = 0x0A;
inline constexpr std::uint64_t kFlags = 0x0C;
inline constexpr std::uint64_t kTotalSize = 0x10;
inline constexpr std::uint64_t kPartitionCount = 0x18;
inline constexpr std::uint64_t kPartitionEntrySize = 0x1C;
inline constexpr std::uint64_t kPartitionTableOffset = 0x20;
inline constexpr std::uint64_t kPartitionTableSize = 0x28;
inline constexpr std::uint64_t kHashRegionOffset = 0x30;
inline constexpr std::uint64_t kHashRegionSize = 0x38;
inline constexpr std::uint64_t kGeneration = 0x40;
inline constexpr std::uint64_t kMinimumVersion = 0x48;
inline constexpr std::uint64_t kSignatureOffset = 0x50;
inline constexpr std::uint64_t kSignatureSize = 0x58;
inline constexpr std::uint64_t kHeaderCrc32c = 0x60;
inline constexpr std::uint64_t kReserved0 = 0x64;
inline constexpr std::uint64_t kReserved1 = 0x68;
inline constexpr std::uint64_t kReserved2 = 0x6C;
inline constexpr std::uint64_t kReserved3 = 0x70;
inline constexpr std::uint64_t kReserved3Size = 16;
}  // namespace header

namespace partition {
inline constexpr std::uint64_t kId = 0x00;
inline constexpr std::uint64_t kFlags = 0x04;
inline constexpr std::uint64_t kOffset = 0x08;
inline constexpr std::uint64_t kSize = 0x10;
inline constexpr std::uint64_t kHashOffset = 0x18;
inline constexpr std::uint64_t kHashSize = 0x20;
inline constexpr std::uint64_t kVersion = 0x28;
inline constexpr std::uint64_t kReserved0 = 0x2C;
inline constexpr std::uint64_t kReserved1 = 0x30;
inline constexpr std::uint64_t kReserved1Size = 8;
}  // namespace partition

// Global image flags.  ROLLBACK_ALLOWED and ROLLBACK_FORBIDDEN are mutually
// exclusive, as are SIGNED and UNSIGNED.  A generation below the minimum is
// accepted only when ROLLBACK_ALLOWED is explicitly set.
enum GlobalFlag : std::uint32_t {
  kFlagRollbackAllowed = 1u << 0,
  kFlagRollbackForbidden = 1u << 1,
  kFlagSigned = 1u << 2,
  kFlagUnsigned = 1u << 3,
};

inline constexpr std::uint32_t kKnownGlobalFlags =
    kFlagRollbackAllowed | kFlagRollbackForbidden | kFlagSigned | kFlagUnsigned;

// Per-partition flags.  The two reset-control flag pairs have the same
// exclusion rules as their global counterparts.
enum PartitionFlag : std::uint32_t {
  kPartitionFlagBootable = 1u << 0,
  kPartitionFlagReadOnly = 1u << 1,
  kPartitionFlagCompressed = 1u << 2,
  kPartitionFlagRollbackAllowed = 1u << 3,
  kPartitionFlagRollbackForbidden = 1u << 4,
  kPartitionFlagSigned = 1u << 5,
  kPartitionFlagUnsigned = 1u << 6,
};

inline constexpr std::uint32_t kKnownPartitionFlags =
    kPartitionFlagBootable | kPartitionFlagReadOnly |
    kPartitionFlagCompressed | kPartitionFlagRollbackAllowed |
    kPartitionFlagRollbackForbidden | kPartitionFlagSigned |
    kPartitionFlagUnsigned;

inline constexpr std::uint32_t kNoPartition = 0xFFFFFFFFu;

enum class ErrorCode : std::uint16_t {
  none = 0,
  truncated_header,
  bad_magic,
  unsupported_version,
  unsupported_header_size,
  header_checksum_mismatch,
  reserved_field_nonzero,
  invalid_image_size,
  invalid_flags,
  conflicting_flags,
  rollback_detected,
  too_many_partitions,
  invalid_partition_table,
  partition_out_of_bounds,
  hash_region_out_of_bounds,
  signature_out_of_bounds,
  partition_overlap,
  duplicate_partition_id,
  truncated_image,
  trailing_data,
};

struct Error {
  ErrorCode code = ErrorCode::none;

  // Absolute stream offset of the first offending byte.  For a truncated
  // stream this is one past the last byte supplied.  For trailing data this is
  // exactly the declared end of the image.
  std::uint64_t offset = 0;

  // Absolute offset of the field that declared the offending value.  This
  // distinguishes, for example, "partition extends beyond the image" from
  // "the partition table ends beyond the image".
  std::uint64_t field_offset = 0;

  std::uint32_t partition_index = kNoPartition;

  [[nodiscard]] explicit operator bool() const noexcept {
    return code != ErrorCode::none;
  }

  [[nodiscard]] std::string_view message() const noexcept;
};

struct PartitionInfo {
  std::uint32_t id = 0;
  std::uint32_t flags = 0;
  std::uint64_t offset = 0;
  std::uint64_t size = 0;
  std::uint64_t hash_offset = 0;
  std::uint64_t hash_size = 0;
  std::uint32_t version = 0;

  [[nodiscard]] constexpr std::uint64_t end() const noexcept {
    return offset + size;
  }
};

struct ImageInfo {
  std::uint16_t format_version = kFormatVersion;
  std::uint32_t flags = 0;
  std::uint64_t total_size = 0;
  std::uint64_t partition_table_offset = 0;
  std::uint64_t partition_table_size = 0;
  std::uint64_t hash_region_offset = 0;
  std::uint64_t hash_region_size = 0;
  std::uint64_t generation = 0;
  std::uint64_t minimum_version = 0;
  std::uint64_t signature_offset = 0;
  std::uint64_t signature_size = 0;
  std::uint32_t header_crc32c = 0;
  std::vector<PartitionInfo> partitions;
};

inline constexpr std::size_t kMemoryBudgetBytes = 2u * 1024u * 1024u;
static_assert(kMaxPartitionTableBytes +
                      static_cast<std::size_t>(kMaxPartitions) *
                          sizeof(PartitionInfo) <=
                  kMemoryBudgetBytes / 2,
              "table and partition metadata must leave room for validation "
              "workspace");

struct Result {
  Error error;
  ImageInfo image;

  // True only after the complete declared stream has been consumed and all
  // structural checks passed.
  bool complete = false;

  [[nodiscard]] bool ok() const noexcept {
    return complete && error.code == ErrorCode::none;
  }

  [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
};

enum class FeedStatus {
  need_more_data,
  complete,
  error,
};

inline constexpr std::uint32_t crc32c(std::span<const std::byte> data,
                                      std::uint32_t seed = 0) noexcept {
  std::uint32_t crc = ~seed;
  for (const std::byte value : data) {
    crc ^= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(value));
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

namespace detail {

constexpr std::uint16_t byte_swap(std::uint16_t value) noexcept {
  return static_cast<std::uint16_t>((value >> 8) | (value << 8));
}

constexpr std::uint32_t byte_swap(std::uint32_t value) noexcept {
  return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8) |
         ((value & 0x00FF0000u) >> 8) | ((value & 0xFF000000u) >> 24);
}

constexpr std::uint64_t byte_swap(std::uint64_t value) noexcept {
  value = ((value & 0x00000000FFFFFFFFull) << 32) |
          ((value & 0xFFFFFFFF00000000ull) >> 32);
  value = ((value & 0x0000FFFF0000FFFFull) << 16) |
          ((value & 0xFFFF0000FFFF0000ull) >> 16);
  value = ((value & 0x00FF00FF00FF00FFull) << 8) |
          ((value & 0xFF00FF00FF00FF00ull) >> 8);
  return value;
}

inline std::uint16_t load_u16(const std::byte* p) noexcept {
  std::uint16_t value = 0;
  std::memcpy(&value, p, sizeof(value));
  if constexpr (std::endian::native == std::endian::big) {
    value = byte_swap(value);
  }
  return value;
}

inline std::uint32_t load_u32(const std::byte* p) noexcept {
  std::uint32_t value = 0;
  std::memcpy(&value, p, sizeof(value));
  if constexpr (std::endian::native == std::endian::big) {
    value = byte_swap(value);
  }
  return value;
}

inline std::uint64_t load_u64(const std::byte* p) noexcept {
  std::uint64_t value = 0;
  std::memcpy(&value, p, sizeof(value));
  if constexpr (std::endian::native == std::endian::big) {
    value = byte_swap(value);
  }
  return value;
}

inline void store_u16(std::byte* p, std::uint16_t value) noexcept {
  if constexpr (std::endian::native == std::endian::big) {
    value = byte_swap(value);
  }
  std::memcpy(p, &value, sizeof(value));
}

inline void store_u32(std::byte* p, std::uint32_t value) noexcept {
  if constexpr (std::endian::native == std::endian::big) {
    value = byte_swap(value);
  }
  std::memcpy(p, &value, sizeof(value));
}

inline void store_u64(std::byte* p, std::uint64_t value) noexcept {
  if constexpr (std::endian::native == std::endian::big) {
    value = byte_swap(value);
  }
  std::memcpy(p, &value, sizeof(value));
}

}  // namespace detail

}  // namespace fwimg
