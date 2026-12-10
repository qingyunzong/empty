#ifndef PSDB_FSP_H
#define PSDB_FSP_H

#include <array>
#include <cstdint>

#include "psdb/bytes.h"
#include "psdb/page.h"
#include "psdb/status.h"

namespace psdb {

inline constexpr std::uint32_t kFspSpaceId = 0;
inline constexpr std::uint32_t kFspNotUsed = 4;
inline constexpr std::uint32_t kFspSize = 8;
inline constexpr std::uint32_t kFspFreeLimit = 12;
inline constexpr std::uint32_t kFspSpaceFlags = 16;
inline constexpr std::uint32_t kFspFragNUsed = 20;
inline constexpr std::uint32_t kFspFree = 24;
inline constexpr std::uint32_t kFspFreeFrag = 24 + kFlstBaseNodeSize;   // 40
inline constexpr std::uint32_t kFspFullFrag = 24 + 2 * kFlstBaseNodeSize;  // 56
inline constexpr std::uint32_t kFspSegId = 24 + 3 * kFlstBaseNodeSize;   // 72
inline constexpr std::uint32_t kFspSegInodesFull = 32 + 3 * kFlstBaseNodeSize;  // 80
inline constexpr std::uint32_t kFspSegInodesFree = 32 + 4 * kFlstBaseNodeSize;  // 96

inline constexpr std::uint32_t kFlstPrevPage = 0;
inline constexpr std::uint32_t kFlstPrevOffset = 4;
inline constexpr std::uint32_t kFlstNextPage = 6;
inline constexpr std::uint32_t kFlstNextOffset = 10;
inline constexpr std::uint32_t kFlstLength = 12;

inline constexpr std::uint32_t kXdesNotInited = 0;
inline constexpr std::uint32_t kXdesFree = 1;
inline constexpr std::uint32_t kXdesFreeFrag = 2;
inline constexpr std::uint32_t kXdesFullFrag = 3;
inline constexpr std::uint32_t kXdesFseg = 4;
inline constexpr std::uint32_t kXdesFsegFrag = 5;
inline constexpr std::uint32_t kXdesBitsPerPage = 2;
inline constexpr std::uint32_t kXdesFreeBit = 0;
inline constexpr std::uint32_t kXdesCleanBit = 1;
inline constexpr std::uint32_t kMaxXdesBitmapBytes = 64;

struct ListBase {
  std::uint32_t prev_page = kFilNull;
  std::uint16_t prev_offset = 0;
  std::uint32_t next_page = kFilNull;
  std::uint16_t next_offset = 0;
  std::uint32_t length = 0;
};

struct FspHeader {
  std::uint32_t space_id = 0;
  std::uint32_t not_used = 0;
  std::uint32_t size = 0;
  std::uint32_t free_limit = 0;
  std::uint32_t space_flags = 0;
  std::uint32_t frag_n_used = 0;
  ListBase free_list{};
  ListBase free_frag_list{};
  ListBase full_frag_list{};
  std::uint64_t seg_id = 0;
  ListBase seg_inodes_full{};
  ListBase seg_inodes_free{};
};

struct XdesEntry {
  std::uint64_t extent_id = 0;
  std::uint32_t state = kXdesNotInited;
  std::uint8_t bitmap_bytes = 0;
  std::array<std::uint8_t, kMaxXdesBitmapBytes> bitmap{};
  std::uint32_t page_free_count = 0;
};

struct XdesPageInfo {
  std::uint32_t page_size = 0;
  std::uint32_t extent_pages = 0;
  std::uint32_t descriptor_size = 0;
  std::uint32_t descriptor_count = 0;
  std::uint32_t descriptors_inited = 0;
  std::uint32_t free_extents = 0;
  std::uint32_t free_frag_extents = 0;
  std::uint32_t full_frag_extents = 0;
  std::uint32_t fseg_extents = 0;
};

[[nodiscard]] std::uint32_t fsp_extent_pages(std::uint32_t page_size) noexcept;
[[nodiscard]] std::uint32_t xdes_bitmap_bytes(std::uint32_t page_size) noexcept;
[[nodiscard]] std::uint32_t xdes_descriptor_size(std::uint32_t page_size) noexcept;
[[nodiscard]] std::uint32_t xdes_descriptor_count(std::uint32_t page_size) noexcept;
[[nodiscard]] bool xdes_page_is_free(const XdesEntry& xdes,
                                     std::uint32_t page_in_extent) noexcept;
[[nodiscard]] std::uint32_t xdes_free_page_count(const XdesEntry& xdes,
                                                 std::uint32_t extent_pages) noexcept;

[[nodiscard]] Status parse_list_base(ByteView page, std::uint32_t offset,
                                     ListBase& out) noexcept;
[[nodiscard]] Status parse_fsp_header(ByteView page, FspHeader& out) noexcept;
[[nodiscard]] Status parse_xdes_entry(ByteView page, std::uint32_t offset,
                                      XdesEntry& out) noexcept;

/**
 * Validate page 0 (FSP_HDR) or a standalone XDES page.  In addition to
 * structural checks this verifies the state/bitmap relationship:
 *   FREE       -> every page marked free
 *   FREE_FRAG  -> at least one free and one used page
 *   FULL_FRAG  -> no free page
 */
[[nodiscard]] Status validate_xdes_page(ByteView page, std::uint32_t file_pages,
                                        XdesPageInfo& out) noexcept;

[[nodiscard]] Status validate_fsp_page(ByteView page, std::uint32_t file_pages,
                                       FspHeader& header,
                                       XdesPageInfo& xdes) noexcept;

}  // namespace psdb

#endif  // PSDB_FSP_H
