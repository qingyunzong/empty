#pragma once

#include "fwimg/fwimg.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace testfw {

struct PartSpec {
  std::uint32_t id = 1;
  std::uint32_t flags = fwimg::kPartitionFlagReadOnly |
                        fwimg::kPartitionFlagSigned;
  std::uint64_t size = 64;
  std::uint64_t hash_size = 32;
  std::uint32_t version = 1;
};

struct ImageSpec {
  std::uint32_t flags = fwimg::kFlagRollbackAllowed | fwimg::kFlagSigned;
  std::uint64_t generation = 5;
  std::uint64_t minimum_version = 3;
  std::uint64_t global_hash_size = 32;
  std::uint64_t signature_size = 64;
  std::vector<PartSpec> parts;
};

struct PartLayout {
  std::uint32_t id = 0;
  std::uint32_t flags = 0;
  std::uint32_t version = 0;
  std::uint64_t data_offset = 0;
  std::uint64_t data_size = 0;
  std::uint64_t hash_offset = 0;
  std::uint64_t hash_size = 0;
};

struct BuiltImage {
  std::vector<std::byte> bytes;
  std::uint64_t total_size = 0;
  std::uint64_t table_offset = 0;
  std::uint64_t table_size = 0;
  std::uint64_t global_hash_offset = 0;
  std::uint64_t global_hash_size = 0;
  std::uint64_t signature_offset = 0;
  std::uint64_t signature_size = 0;
  std::vector<PartLayout> parts;
};

inline void write_u16(std::vector<std::byte>& bytes, std::uint64_t offset,
                      std::uint16_t value) {
  fwimg::detail::store_u16(bytes.data() + offset, value);
}

inline void write_u32(std::vector<std::byte>& bytes, std::uint64_t offset,
                      std::uint32_t value) {
  fwimg::detail::store_u32(bytes.data() + offset, value);
}

inline void write_u64(std::vector<std::byte>& bytes, std::uint64_t offset,
                      std::uint64_t value) {
  fwimg::detail::store_u64(bytes.data() + offset, value);
}

inline void fix_header_crc(std::vector<std::byte>& bytes) {
  write_u32(bytes, fwimg::header::kHeaderCrc32c, 0);
  const auto header = std::span<const std::byte>(bytes.data(), fwimg::kHeaderSize);
  write_u32(bytes, fwimg::header::kHeaderCrc32c, fwimg::crc32c(header));
}

inline BuiltImage build_image(const ImageSpec& spec) {
  BuiltImage result;
  result.table_offset = fwimg::kHeaderSize;
  result.table_size =
      static_cast<std::uint64_t>(spec.parts.size()) * fwimg::kPartitionEntrySize;
  result.global_hash_size = spec.global_hash_size;
  result.signature_size =
      (spec.flags & fwimg::kFlagSigned) != 0 ? spec.signature_size : 0;

  std::uint64_t cursor = result.table_offset + result.table_size;
  result.parts.reserve(spec.parts.size());
  for (const PartSpec& part : spec.parts) {
    PartLayout layout;
    layout.id = part.id;
    layout.flags = part.flags;
    layout.version = part.version;
    layout.data_offset = cursor;
    layout.data_size = part.size;
    cursor += part.size;
    if (part.hash_size != 0) {
      layout.hash_offset = cursor;
      layout.hash_size = part.hash_size;
      cursor += part.hash_size;
    }
    result.parts.push_back(layout);
  }
  if (result.global_hash_size != 0) {
    result.global_hash_offset = cursor;
    cursor += result.global_hash_size;
  }
  if (result.signature_size != 0) {
    result.signature_offset = cursor;
    cursor += result.signature_size;
  }
  result.total_size = cursor;
  result.bytes.assign(static_cast<std::size_t>(cursor), std::byte{0});

  auto& bytes = result.bytes;
  std::copy(fwimg::kMagic.begin(), fwimg::kMagic.end(), bytes.begin());
  write_u16(bytes, fwimg::header::kFormatVersion, fwimg::kFormatVersion);
  write_u16(bytes, fwimg::header::kHeaderSize, fwimg::kHeaderSize);
  write_u32(bytes, fwimg::header::kFlags, spec.flags);
  write_u64(bytes, fwimg::header::kTotalSize, result.total_size);
  write_u32(bytes, fwimg::header::kPartitionCount,
            static_cast<std::uint32_t>(spec.parts.size()));
  write_u32(bytes, fwimg::header::kPartitionEntrySize,
            fwimg::kPartitionEntrySize);
  write_u64(bytes, fwimg::header::kPartitionTableOffset, result.table_offset);
  write_u64(bytes, fwimg::header::kPartitionTableSize, result.table_size);
  write_u64(bytes, fwimg::header::kHashRegionOffset,
            result.global_hash_offset);
  write_u64(bytes, fwimg::header::kHashRegionSize, result.global_hash_size);
  write_u64(bytes, fwimg::header::kGeneration, spec.generation);
  write_u64(bytes, fwimg::header::kMinimumVersion, spec.minimum_version);
  write_u64(bytes, fwimg::header::kSignatureOffset, result.signature_offset);
  write_u64(bytes, fwimg::header::kSignatureSize, result.signature_size);

  for (std::size_t i = 0; i < result.parts.size(); ++i) {
    const PartLayout& part = result.parts[i];
    const std::uint64_t base =
        result.table_offset + i * fwimg::kPartitionEntrySize;
    write_u32(bytes, base + fwimg::partition::kId, part.id);
    write_u32(bytes, base + fwimg::partition::kFlags, part.flags);
    write_u64(bytes, base + fwimg::partition::kOffset, part.data_offset);
    write_u64(bytes, base + fwimg::partition::kSize, part.data_size);
    write_u64(bytes, base + fwimg::partition::kHashOffset, part.hash_offset);
    write_u64(bytes, base + fwimg::partition::kHashSize, part.hash_size);
    write_u32(bytes, base + fwimg::partition::kVersion, part.version);
    for (std::uint64_t j = 0; j < part.data_size; ++j) {
      bytes[static_cast<std::size_t>(part.data_offset + j)] =
          static_cast<std::byte>((part.id + j) & 0xFFu);
    }
  }

  fix_header_crc(bytes);
  return result;
}

}  // namespace testfw
