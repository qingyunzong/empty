#include "psdb/page.h"

namespace psdb {

const char* page_type_name(std::uint16_t type) noexcept {
  switch (type) {
    case kPageTypeUndoLog:
      return "UNDO_LOG";
    case kPageTypeInode:
      return "INODE";
    case kPageTypeIbufFreeList:
      return "IBUF_FREE_LIST";
    case kPageTypeIbufBitmap:
      return "IBUF_BITMAP";
    case kPageTypeSys:
      return "SYS";
    case kPageTypeFspHdr:
      return "FSP_HDR";
    case kPageTypeXdes:
      return "XDES";
    case kPageTypeBlob:
      return "BLOB";
    case kPageTypeZblob:
      return "ZBLOB";
    case kPageTypeZblob2:
      return "ZBLOB2";
    case kPageTypeCompressed:
      return "COMPRESSED";
    case kPageTypeEncrypted:
      return "ENCRYPTED";
    case kPageTypeSdi:
      return "SDI";
    case kPageTypeRtree:
      return "RTREE";
    case kPageTypeIndex:
      return "INDEX";
    default:
      return "UNKNOWN";
  }
}

bool is_supported_page_size(std::uint32_t page_size) noexcept {
  switch (page_size) {
    case 4096:
    case 8192:
    case 16384:
    case 32768:
    case 65536:
      return true;
    default:
      return false;
  }
}

Status parse_fil_header(ByteView page, FilHeader& out) noexcept {
  if (page.size() < kFilPageData + kFilPageDataEnd) {
    return status_error(ErrorCode::short_buffer, 0,
                        static_cast<std::uint32_t>(page.size()));
  }

  FilHeader h{};
  checked_be32(page, kFilPageSpaceOrChecksum, h.checksum);
  checked_be32(page, kFilPageOffset, h.page_no);
  checked_be32(page, kFilPagePrev, h.prev_page);
  checked_be32(page, kFilPageNext, h.next_page);
  checked_be64(page, kFilPageLsn, h.lsn);
  checked_be16(page, kFilPageType, h.page_type);
  checked_be64(page, kFilPageFileFlushLsn, h.flush_lsn);
  checked_be32(page, kFilPageArchLogNoOrSpaceId, h.space_id);
  out = h;
  return status_ok();
}

Status verify_page(ByteView page, VerifyOptions options,
                   PageVerification& out) noexcept {
  if (!is_supported_page_size(static_cast<std::uint32_t>(page.size()))) {
    return status_error(ErrorCode::bad_page_size, 0,
                        static_cast<std::uint32_t>(page.size()));
  }

  FilHeader h{};
  const Status header_status = parse_fil_header(page, h);
  if (!header_status.ok()) return header_status;

  PageVerification result{};
  result.header = h;
  result.page_size = static_cast<std::uint32_t>(page.size());
  const std::size_t trailer_offset = page.size() - kFilPageDataEnd;

  std::uint32_t trailer_checksum = 0;
  std::uint32_t trailer_lsn = 0;
  checked_be32(page, trailer_offset, trailer_checksum);
  checked_be32(page, page.size() - 4, trailer_lsn);
  result.trailer_checksum = trailer_checksum;
  result.trailer_lsn = trailer_lsn;

  if (options.verify_page_number && options.expected_page_no != 0xFFFFFFFFu &&
      h.page_no != options.expected_page_no) {
    return status_error(ErrorCode::bad_page_number, 0, h.page_no);
  }

  const std::uint32_t computed = innodb_page_crc32c(page);
  result.computed_checksum = computed;
  const bool zero_checksum = h.checksum == 0 && options.allow_zero_checksum;
  result.checksum_valid = zero_checksum || !options.verify_checksum ||
                          h.checksum == computed;
  if (!result.checksum_valid) {
    out = result;
    return status_error(ErrorCode::checksum_mismatch, kFilPageSpaceOrChecksum,
                        h.checksum);
  }

  // The low 32 bits of FIL_PAGE_LSN must match the final four bytes of the
  // page trailer.  InnoDB uses this as its first torn-write detector.
  const std::uint32_t lsn_low = static_cast<std::uint32_t>(h.lsn & 0xFFFFFFFFu);
  result.trailer_lsn_valid = (trailer_lsn == lsn_low);
  if (!result.trailer_lsn_valid) {
    out = result;
    return status_error(ErrorCode::trailer_lsn_mismatch,
                        static_cast<std::uint32_t>(page.size() - 4), trailer_lsn);
  }

  out = result;
  return status_ok();
}

}  // namespace psdb
