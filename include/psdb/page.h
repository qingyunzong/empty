#ifndef PSDB_PAGE_H
#define PSDB_PAGE_H

#include <cstddef>
#include <cstdint>
#include <span>

#include "psdb/bytes.h"
#include "psdb/crc32c.h"
#include "psdb/status.h"

namespace psdb {

// ---------------------------------------------------------------------------
// InnoDB on-disk constants.  All multi-byte integer fields in InnoDB pages
// are big-endian ("mach" format), unlike the host CPU.
// ---------------------------------------------------------------------------
inline constexpr std::uint32_t kFilPageSpaceOrChecksum = 0;
inline constexpr std::uint32_t kFilPageOffset = 4;
inline constexpr std::uint32_t kFilPagePrev = 8;
inline constexpr std::uint32_t kFilPageNext = 12;
inline constexpr std::uint32_t kFilPageLsn = 16;
inline constexpr std::uint32_t kFilPageType = 24;
inline constexpr std::uint32_t kFilPageFileFlushLsn = 26;
inline constexpr std::uint32_t kFilPageArchLogNoOrSpaceId = 34;
inline constexpr std::uint32_t kFilPageData = 38;
inline constexpr std::uint32_t kFilPageEndLsnOldChecksum = 8;
inline constexpr std::uint32_t kFilPageDataEnd = 8;
inline constexpr std::uint32_t kFilNull = 0xFFFFFFFFu;

inline constexpr std::uint16_t kPageTypeUndoLog = 2;
inline constexpr std::uint16_t kPageTypeInode = 3;
inline constexpr std::uint16_t kPageTypeIbufFreeList = 4;
inline constexpr std::uint16_t kPageTypeIbufBitmap = 5;
inline constexpr std::uint16_t kPageTypeSys = 6;
inline constexpr std::uint16_t kPageTypeFspHdr = 8;
inline constexpr std::uint16_t kPageTypeXdes = 9;
inline constexpr std::uint16_t kPageTypeBlob = 10;
inline constexpr std::uint16_t kPageTypeZblob = 11;
inline constexpr std::uint16_t kPageTypeZblob2 = 12;
inline constexpr std::uint16_t kPageTypeCompressed = 14;
inline constexpr std::uint16_t kPageTypeEncrypted = 15;
inline constexpr std::uint16_t kPageTypeSdi = 17853;
inline constexpr std::uint16_t kPageTypeRtree = 17854;
inline constexpr std::uint16_t kPageTypeIndex = 17855;

inline constexpr std::uint32_t kFspHeaderOffset = kFilPageData;
inline constexpr std::uint32_t kFspHeaderSize = 112;
inline constexpr std::uint32_t kFspXdesOffset = kFspHeaderOffset + kFspHeaderSize;  // 150
inline constexpr std::uint32_t kFlstBaseNodeSize = 16;
inline constexpr std::uint32_t kFlstNodeSize = 12;
inline constexpr std::uint32_t kXdesBitmapOffset = 24;
inline constexpr std::uint32_t kXdesStateOffset = 20;
inline constexpr std::uint32_t kXdesIdOffset = 0;
inline constexpr std::uint32_t kXdesListOffset = 8;

inline constexpr std::uint32_t kFsegInodePageNodeSize = 12;
inline constexpr std::uint32_t kFsegInodeSize = 192;
inline constexpr std::uint32_t kFsegInodeOffset =
    kFilPageData + kFsegInodePageNodeSize;  // 50
inline constexpr std::uint32_t kFsegMagicN = 97937874u;
inline constexpr std::uint64_t kFsegIdZero = 0;

inline constexpr std::uint32_t kPageHeaderOffset = kFilPageData;
inline constexpr std::uint32_t kPageHeaderSize = 36;
inline constexpr std::uint32_t kPageSegmentHeaderSize = 10;
inline constexpr std::uint32_t kPageData =
    kFilPageData + kPageHeaderSize + 2 * kPageSegmentHeaderSize;  // 94
inline constexpr std::uint32_t kPageNewInfimum = 99;
inline constexpr std::uint32_t kPageNewSupremum = 112;
inline constexpr std::uint32_t kPageNewSupremumEnd = 120;
inline constexpr std::uint32_t kPageOldInfimum = 101;
inline constexpr std::uint32_t kPageOldSupremum = 116;
inline constexpr std::uint32_t kPageOldSupremumEnd = 124;
inline constexpr std::uint16_t kPageHeapCompactFlag = 0x8000;
inline constexpr std::uint16_t kPageNHeapMask = 0x7FFFu;

inline constexpr std::uint16_t kRecStatusOrdinary = 0;
inline constexpr std::uint16_t kRecStatusNodePtr = 1;
inline constexpr std::uint16_t kRecStatusInfimum = 2;
inline constexpr std::uint16_t kRecStatusSupremum = 3;
inline constexpr std::uint8_t kRecInfoMinRecFlag = 0x10;
inline constexpr std::uint8_t kRecInfoDeletedFlag = 0x20;
inline constexpr std::uint32_t kRecNewExtraBytes = 5;
inline constexpr std::uint32_t kRecOldExtraBytes = 6;

inline constexpr std::uint16_t kBtrBlobHdrPartLen = 0;
inline constexpr std::uint16_t kBtrBlobHdrNextPageNo = 4;
inline constexpr std::uint16_t kBtrBlobHdrData = 8;
inline constexpr std::uint32_t kBlobRefSize = 20;

[[nodiscard]] const char* page_type_name(std::uint16_t type) noexcept;

struct FilHeader {
  std::uint32_t checksum = 0;
  std::uint32_t page_no = 0;
  std::uint32_t prev_page = kFilNull;
  std::uint32_t next_page = kFilNull;
  std::uint64_t lsn = 0;
  std::uint16_t page_type = 0;
  std::uint64_t flush_lsn = 0;
  std::uint32_t space_id = 0;
};

struct VerifyOptions {
  bool verify_checksum = true;
  bool verify_trailer_lsn = true;
  bool verify_page_number = true;
  /// Permit a zero checksum field for never-written pages.
  bool allow_zero_checksum = false;
  /// Expected page number; UINT32_MAX disables the check.
  std::uint32_t expected_page_no = 0xFFFFFFFFu;
};

struct PageVerification {
  FilHeader header{};
  std::uint32_t computed_checksum = 0;
  std::uint32_t trailer_checksum = 0;
  std::uint32_t trailer_lsn = 0;
  std::uint32_t page_size = 0;
  bool checksum_valid = false;
  bool trailer_lsn_valid = false;
};

[[nodiscard]] bool is_supported_page_size(std::uint32_t page_size) noexcept;

[[nodiscard]] Status parse_fil_header(ByteView page, FilHeader& out) noexcept;

/**
 * Verify a raw 16 KiB (or other supported size) page: page number, official
 * InnoDB CRC32C, and FIL_PAGE_LSN/trailer sequence agreement.
 * This function never reads outside `page`.
 */
[[nodiscard]] Status verify_page(ByteView page, VerifyOptions options,
                                 PageVerification& out) noexcept;

[[nodiscard]] inline Status verify_page(ByteView page, PageVerification& out) noexcept {
  VerifyOptions options;
  options.expected_page_no = 0xFFFFFFFFu;
  return verify_page(page, options, out);
}

}  // namespace psdb

#endif  // PSDB_PAGE_H
