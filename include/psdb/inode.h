#ifndef PSDB_INODE_H
#define PSDB_INODE_H

#include <array>
#include <cstdint>

#include "psdb/bytes.h"
#include "psdb/fsp.h"
#include "psdb/page.h"
#include "psdb/status.h"

namespace psdb {

inline constexpr std::uint32_t kFsegId = 0;
inline constexpr std::uint32_t kFsegNotFullNUsed = 8;
inline constexpr std::uint32_t kFsegFree = 12;
inline constexpr std::uint32_t kFsegNotFull = 12 + kFlstBaseNodeSize;   // 28
inline constexpr std::uint32_t kFsegFull = 12 + 2 * kFlstBaseNodeSize;  // 44
inline constexpr std::uint32_t kFsegMagicNOffset = 12 + 3 * kFlstBaseNodeSize;  // 60
inline constexpr std::uint32_t kFsegFragArr =
    16 + 3 * kFlstBaseNodeSize;  // 64
inline constexpr std::uint32_t kFsegFragCount = 32;

struct InodeEntry {
  std::uint64_t segment_id = 0;
  std::uint32_t not_full_n_used = 0;
  ListBase free_extents{};
  ListBase not_full_extents{};
  ListBase full_extents{};
  std::uint32_t magic = 0;
  std::array<std::uint32_t, kFsegFragCount> fragments{};
  bool initialized = false;
};

struct InodePageInfo {
  std::uint32_t page_size = 0;
  std::uint32_t entry_count = 0;
  std::uint32_t initialized_entries = 0;
  std::uint32_t free_entries = 0;
  std::uint32_t bad_magic_entries = 0;
};

[[nodiscard]] std::uint32_t inode_entry_count(std::uint32_t page_size) noexcept;

[[nodiscard]] Status parse_inode_entry(ByteView page,
                                       std::uint32_t entry_index,
                                       InodeEntry& out) noexcept;

/**
 * Validate an INODE page (page type 3): the page-level INODE list node,
 * all 192-byte segment entries, magic numbers and fragment page numbers.
 */
[[nodiscard]] Status validate_inode_page(ByteView page,
                                         std::uint32_t file_pages,
                                         InodePageInfo& out) noexcept;

}  // namespace psdb

#endif  // PSDB_INODE_H
