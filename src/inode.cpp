#include "psdb/inode.h"

namespace psdb {
namespace {

bool valid_fragment_page(std::uint32_t page_no, std::uint32_t file_pages) noexcept {
  return page_no == kFilNull || (file_pages == 0 || page_no < file_pages);
}

Status validate_inode_list_base(ByteView page, const ListBase& list,
                                std::uint32_t file_pages,
                                std::uint32_t page_size,
                                std::uint32_t entry_offset) noexcept {
  (void)page;
  if (list.prev_page != kFilNull) {
    if (file_pages != 0 && list.prev_page >= file_pages) {
      return status_error(ErrorCode::bad_list_node, entry_offset, list.prev_page);
    }
    if (static_cast<std::uint32_t>(list.prev_offset) >= page_size) {
      return status_error(ErrorCode::bad_list_node, entry_offset,
                          list.prev_offset);
    }
  }
  if (list.next_page != kFilNull) {
    if (file_pages != 0 && list.next_page >= file_pages) {
      return status_error(ErrorCode::bad_list_node, entry_offset, list.next_page);
    }
    if (static_cast<std::uint32_t>(list.next_offset) >= page_size) {
      return status_error(ErrorCode::bad_list_node, entry_offset,
                          list.next_offset);
    }
  }
  return status_ok();
}

}  // namespace

std::uint32_t inode_entry_count(std::uint32_t page_size) noexcept {
  if (page_size < kFsegInodeOffset + kFilPageDataEnd) return 0;
  return (page_size - kFsegInodeOffset - kFilPageDataEnd) / kFsegInodeSize;
}

Status parse_inode_entry(ByteView page, std::uint32_t entry_index,
                         InodeEntry& out) noexcept {
  const std::uint32_t count = inode_entry_count(
      static_cast<std::uint32_t>(page.size()));
  if (entry_index >= count) {
    return status_error(ErrorCode::invalid_argument, 0, entry_index);
  }

  const std::uint32_t base = kFsegInodeOffset + entry_index * kFsegInodeSize;
  InodeEntry e{};
  checked_be64(page, base + kFsegId, e.segment_id);
  checked_be32(page, base + kFsegNotFullNUsed, e.not_full_n_used);
  const Status s1 = parse_list_base(page, base + kFsegFree, e.free_extents);
  const Status s2 = parse_list_base(page, base + kFsegNotFull,
                                    e.not_full_extents);
  const Status s3 = parse_list_base(page, base + kFsegFull, e.full_extents);
  if (!s1.ok()) return s1;
  if (!s2.ok()) return s2;
  if (!s3.ok()) return s3;
  checked_be32(page, base + kFsegMagicNOffset, e.magic);
  for (std::uint32_t i = 0; i < kFsegFragCount; ++i) {
    checked_be32(page, base + kFsegFragArr + i * 4, e.fragments[i]);
  }
  e.initialized = (e.segment_id != kFsegIdZero);
  out = e;
  return status_ok();
}

Status validate_inode_page(ByteView page, std::uint32_t file_pages,
                           InodePageInfo& out) noexcept {
  if (!is_supported_page_size(static_cast<std::uint32_t>(page.size()))) {
    return status_error(ErrorCode::bad_page_size, 0,
                        static_cast<std::uint32_t>(page.size()));
  }

  FilHeader fil{};
  const Status hs = parse_fil_header(page, fil);
  if (!hs.ok()) return hs;
  if (fil.page_type != kPageTypeInode) {
    return status_error(ErrorCode::page_type_mismatch, kFilPageType,
                        fil.page_type);
  }

  const std::uint32_t page_size = static_cast<std::uint32_t>(page.size());
  InodePageInfo info{};
  info.page_size = page_size;
  info.entry_count = inode_entry_count(page_size);
  if (info.entry_count == 0) {
    return status_error(ErrorCode::corrupt_inode, kFsegInodeOffset);
  }

  // Page-level INODE list node lives just after the FIL header.
  std::uint32_t prev_page = kFilNull;
  std::uint32_t next_page = kFilNull;
  std::uint16_t prev_offset = 0;
  std::uint16_t next_offset = 0;
  checked_be32(page, kFilPageData + kFlstPrevPage, prev_page);
  checked_be16(page, kFilPageData + kFlstPrevOffset, prev_offset);
  checked_be32(page, kFilPageData + kFlstNextPage, next_page);
  checked_be16(page, kFilPageData + kFlstNextOffset, next_offset);
  if (prev_page != kFilNull) {
    if ((file_pages != 0 && prev_page >= file_pages) ||
        static_cast<std::uint32_t>(prev_offset) >= page_size) {
      return status_error(ErrorCode::bad_list_node, kFilPageData, prev_page);
    }
  }
  if (next_page != kFilNull) {
    if ((file_pages != 0 && next_page >= file_pages) ||
        static_cast<std::uint32_t>(next_offset) >= page_size) {
      return status_error(ErrorCode::bad_list_node, kFilPageData, next_page);
    }
  }

  for (std::uint32_t i = 0; i < info.entry_count; ++i) {
    InodeEntry e{};
    const std::uint32_t base = kFsegInodeOffset + i * kFsegInodeSize;
    const Status ps = parse_inode_entry(page, i, e);
    if (!ps.ok()) return ps;

    if (!e.initialized) {
      ++info.free_entries;
      // Idle entries are normally zeroed.  Reject only values that would
      // claim a malformed list or fragment pointer.
      for (std::uint32_t frag : e.fragments) {
        if (frag != 0 && frag != kFilNull &&
            !valid_fragment_page(frag, file_pages)) {
          return status_error(ErrorCode::corrupt_inode,
                              base + kFsegFragArr, frag);
        }
      }
      continue;
    }

    ++info.initialized_entries;
    if (e.magic != kFsegMagicN) {
      ++info.bad_magic_entries;
      return status_error(ErrorCode::corrupt_inode,
                          base + kFsegMagicNOffset, e.magic);
    }
    const Status l1 = validate_inode_list_base(
        page, e.free_extents, file_pages, page_size, base + kFsegFree);
    const Status l2 = validate_inode_list_base(
        page, e.not_full_extents, file_pages, page_size, base + kFsegNotFull);
    const Status l3 = validate_inode_list_base(
        page, e.full_extents, file_pages, page_size, base + kFsegFull);
    if (!l1.ok()) return l1;
    if (!l2.ok()) return l2;
    if (!l3.ok()) return l3;

    for (std::uint32_t j = 0; j < kFsegFragCount; ++j) {
      const std::uint32_t frag = e.fragments[j];
      if (!valid_fragment_page(frag, file_pages)) {
        return status_error(ErrorCode::corrupt_inode,
                            base + kFsegFragArr + j * 4, frag);
      }
    }
  }

  out = info;
  return status_ok();
}

}  // namespace psdb
