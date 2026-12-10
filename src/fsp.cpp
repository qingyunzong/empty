#include "psdb/fsp.h"

#include <algorithm>

namespace psdb {
namespace {

void decode_list_node(ByteView page, std::uint32_t offset, std::uint32_t& prev,
                      std::uint16_t& prev_off, std::uint32_t& next,
                      std::uint16_t& next_off) noexcept {
  checked_be32(page, offset + kFlstPrevPage, prev);
  checked_be16(page, offset + kFlstPrevOffset, prev_off);
  checked_be32(page, offset + kFlstNextPage, next);
  checked_be16(page, offset + kFlstNextOffset, next_off);
}

bool valid_addr(std::uint32_t page_no, std::uint16_t offset,
                std::uint32_t file_pages, std::uint32_t page_size) noexcept {
  if (page_no == kFilNull) return true;
  if (file_pages != 0 && page_no >= file_pages) return false;
  return static_cast<std::uint32_t>(offset) < page_size;
}

Status validate_list_base(ByteView page, const ListBase& list,
                          std::uint32_t file_pages,
                          std::uint32_t page_size) noexcept {
  (void)page;
  if (!valid_addr(list.prev_page, list.prev_offset, file_pages, page_size) ||
      !valid_addr(list.next_page, list.next_offset, file_pages, page_size)) {
    return status_error(ErrorCode::bad_list_node, 0, list.next_page);
  }
  return status_ok();
}

}  // namespace

std::uint32_t fsp_extent_pages(std::uint32_t page_size) noexcept {
  const std::uint32_t one_mib = 1u << 20;
  const std::uint32_t pages = one_mib / page_size;
  return std::max<std::uint32_t>(64, pages);
}

std::uint32_t xdes_bitmap_bytes(std::uint32_t page_size) noexcept {
  const std::uint32_t extent_pages = fsp_extent_pages(page_size);
  return (extent_pages * kXdesBitsPerPage + 7) / 8;
}

std::uint32_t xdes_descriptor_size(std::uint32_t page_size) noexcept {
  return kXdesBitmapOffset + xdes_bitmap_bytes(page_size);
}

std::uint32_t xdes_descriptor_count(std::uint32_t page_size) noexcept {
  if (page_size < kFspXdesOffset + 8) return 0;
  const std::uint32_t by_space =
      (page_size - kFspXdesOffset - kFilPageDataEnd) /
      xdes_descriptor_size(page_size);
  const std::uint32_t by_coverage = page_size / fsp_extent_pages(page_size);
  return std::min(by_space, by_coverage);
}

bool xdes_page_is_free(const XdesEntry& xdes,
                       std::uint32_t page_in_extent) noexcept {
  if (page_in_extent >= xdes.bitmap_bytes * 4u) return false;
  const std::uint32_t bit = page_in_extent * kXdesBitsPerPage + kXdesFreeBit;
  return ((xdes.bitmap[bit / 8] >> (bit % 8)) & 1u) != 0;
}

std::uint32_t xdes_free_page_count(const XdesEntry& xdes,
                                   std::uint32_t extent_pages) noexcept {
  std::uint32_t count = 0;
  for (std::uint32_t i = 0; i < extent_pages; ++i) {
    if (xdes_page_is_free(xdes, i)) ++count;
  }
  return count;
}

Status parse_list_base(ByteView page, std::uint32_t offset,
                       ListBase& out) noexcept {
  if (offset > page.size() || page.size() - offset < kFlstBaseNodeSize) {
    return status_error(ErrorCode::short_buffer, offset);
  }
  ListBase list{};
  decode_list_node(page, offset, list.prev_page, list.prev_offset, list.next_page,
                   list.next_offset);
  checked_be32(page, offset + kFlstLength, list.length);
  out = list;
  return status_ok();
}

Status parse_fsp_header(ByteView page, FspHeader& out) noexcept {
  if (page.size() < kFspHeaderOffset + kFspHeaderSize) {
    return status_error(ErrorCode::short_buffer, kFspHeaderOffset);
  }

  FspHeader h{};
  const std::uint32_t base = kFspHeaderOffset;
  checked_be32(page, base + kFspSpaceId, h.space_id);
  checked_be32(page, base + kFspNotUsed, h.not_used);
  checked_be32(page, base + kFspSize, h.size);
  checked_be32(page, base + kFspFreeLimit, h.free_limit);
  checked_be32(page, base + kFspSpaceFlags, h.space_flags);
  checked_be32(page, base + kFspFragNUsed, h.frag_n_used);
  const Status s1 = parse_list_base(page, base + kFspFree, h.free_list);
  const Status s2 = parse_list_base(page, base + kFspFreeFrag, h.free_frag_list);
  const Status s3 = parse_list_base(page, base + kFspFullFrag, h.full_frag_list);
  if (!s1.ok()) return s1;
  if (!s2.ok()) return s2;
  if (!s3.ok()) return s3;
  checked_be64(page, base + kFspSegId, h.seg_id);
  const Status s4 = parse_list_base(page, base + kFspSegInodesFull,
                                    h.seg_inodes_full);
  const Status s5 = parse_list_base(page, base + kFspSegInodesFree,
                                    h.seg_inodes_free);
  if (!s4.ok()) return s4;
  if (!s5.ok()) return s5;

  out = h;
  return status_ok();
}

Status parse_xdes_entry(ByteView page, std::uint32_t offset,
                        XdesEntry& out) noexcept {
  const std::uint32_t page_size = static_cast<std::uint32_t>(page.size());
  const std::uint32_t descriptor_size = xdes_descriptor_size(page_size);
  if (offset > page.size() || page.size() - offset < descriptor_size) {
    return status_error(ErrorCode::short_buffer, offset);
  }

  XdesEntry x{};
  checked_be64(page, offset + kXdesIdOffset, x.extent_id);
  checked_be32(page, offset + kXdesStateOffset, x.state);
  x.bitmap_bytes = static_cast<std::uint8_t>(xdes_bitmap_bytes(page_size));
  for (std::uint32_t i = 0; i < x.bitmap_bytes; ++i) {
    x.bitmap[i] = byte_at(page, offset + kXdesBitmapOffset + i);
  }
  x.page_free_count =
      xdes_free_page_count(x, fsp_extent_pages(page_size));
  out = x;
  return status_ok();
}

Status validate_xdes_page(ByteView page, std::uint32_t file_pages,
                          XdesPageInfo& out) noexcept {
  if (!is_supported_page_size(static_cast<std::uint32_t>(page.size()))) {
    return status_error(ErrorCode::bad_page_size, 0,
                        static_cast<std::uint32_t>(page.size()));
  }

  FilHeader fil{};
  const Status hs = parse_fil_header(page, fil);
  if (!hs.ok()) return hs;
  if (fil.page_type != kPageTypeFspHdr && fil.page_type != kPageTypeXdes) {
    return status_error(ErrorCode::page_type_mismatch, kFilPageType,
                        fil.page_type);
  }

  XdesPageInfo info{};
  info.page_size = static_cast<std::uint32_t>(page.size());
  info.extent_pages = fsp_extent_pages(info.page_size);
  info.descriptor_size = xdes_descriptor_size(info.page_size);
  info.descriptor_count = xdes_descriptor_count(info.page_size);
  if (info.descriptor_count == 0) {
    return status_error(ErrorCode::corrupt_xdes, kFspXdesOffset);
  }

  FspHeader fsp{};
  if (fil.page_type == kPageTypeFspHdr) {
    const Status fs = parse_fsp_header(page, fsp);
    if (!fs.ok()) return fs;
    if (fsp.free_limit > fsp.size) {
      return status_error(ErrorCode::corrupt_fsp_header, kFspHeaderOffset +
                                                            kFspFreeLimit,
                          fsp.free_limit);
    }
    if (file_pages != 0 && fsp.size > file_pages) {
      return status_error(ErrorCode::corrupt_fsp_header,
                          kFspHeaderOffset + kFspSize, fsp.size);
    }
    const std::uint64_t max_frag_used =
        static_cast<std::uint64_t>(fsp.free_frag_list.length) *
        info.extent_pages;
    if (fsp.frag_n_used > max_frag_used) {
      return status_error(ErrorCode::corrupt_fsp_header,
                          kFspHeaderOffset + kFspFragNUsed, fsp.frag_n_used);
    }
    Status ls = validate_list_base(page, fsp.free_list, file_pages,
                                   info.page_size);
    if (!ls.ok()) return ls;
    ls = validate_list_base(page, fsp.free_frag_list, file_pages, info.page_size);
    if (!ls.ok()) return ls;
    ls = validate_list_base(page, fsp.full_frag_list, file_pages, info.page_size);
    if (!ls.ok()) return ls;
    ls = validate_list_base(page, fsp.seg_inodes_full, file_pages,
                            info.page_size);
    if (!ls.ok()) return ls;
    ls = validate_list_base(page, fsp.seg_inodes_free, file_pages,
                            info.page_size);
    if (!ls.ok()) return ls;
  }

  for (std::uint32_t i = 0; i < info.descriptor_count; ++i) {
    XdesEntry x{};
    const std::uint32_t off = kFspXdesOffset + i * info.descriptor_size;
    const Status xs = parse_xdes_entry(page, off, x);
    if (!xs.ok()) return xs;
    if (x.state > kXdesFsegFrag) {
      return status_error(ErrorCode::corrupt_xdes, off + kXdesStateOffset,
                          x.state);
    }
    if (x.state == kXdesNotInited) continue;

    ++info.descriptors_inited;
    switch (x.state) {
      case kXdesFree:
        if (x.page_free_count != info.extent_pages) {
          return status_error(ErrorCode::corrupt_xdes, off + kXdesBitmapOffset,
                              x.page_free_count);
        }
        ++info.free_extents;
        break;
      case kXdesFreeFrag:
        if (x.page_free_count == 0 || x.page_free_count == info.extent_pages) {
          return status_error(ErrorCode::corrupt_xdes, off + kXdesBitmapOffset,
                              x.page_free_count);
        }
        ++info.free_frag_extents;
        break;
      case kXdesFullFrag:
        if (x.page_free_count != 0) {
          return status_error(ErrorCode::corrupt_xdes, off + kXdesBitmapOffset,
                              x.page_free_count);
        }
        ++info.full_frag_extents;
        break;
      case kXdesFseg:
      case kXdesFsegFrag:
        if (x.extent_id == 0) {
          return status_error(ErrorCode::corrupt_xdes, off + kXdesIdOffset);
        }
        ++info.fseg_extents;
        break;
      default:
        break;
    }
  }

  out = info;
  return status_ok();
}

Status validate_fsp_page(ByteView page, std::uint32_t file_pages,
                         FspHeader& header, XdesPageInfo& xdes) noexcept {
  FilHeader fil{};
  const Status hs = parse_fil_header(page, fil);
  if (!hs.ok()) return hs;
  if (fil.page_type != kPageTypeFspHdr) {
    return status_error(ErrorCode::page_type_mismatch, kFilPageType,
                        fil.page_type);
  }
  if (fil.page_no != 0) {
    return status_error(ErrorCode::bad_page_number, kFilPageOffset, fil.page_no);
  }
  const Status xs = validate_xdes_page(page, file_pages, xdes);
  if (!xs.ok()) return xs;
  return parse_fsp_header(page, header);
}

}  // namespace psdb
