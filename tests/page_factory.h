#ifndef PSDB_TEST_PAGE_FACTORY_H
#define PSDB_TEST_PAGE_FACTORY_H

#include <cstdint>
#include <cstring>
#include <vector>

#include "psdb/bytes.h"
#include "psdb/crc32c.h"
#include "psdb/fsp.h"
#include "psdb/index_page.h"
#include "psdb/inode.h"
#include "psdb/page.h"
#include "psdb/record.h"

namespace psdb::test {

inline std::vector<std::byte> make_page(std::uint32_t page_size) {
  return std::vector<std::byte>(page_size, std::byte{0});
}

inline ByteView view(const std::vector<std::byte>& page) {
  return ByteView(page.data(), page.size());
}

inline MutableByteView mview(std::vector<std::byte>& page) {
  return MutableByteView(page.data(), page.size());
}

inline void put16(std::vector<std::byte>& p, std::size_t off,
                  std::uint16_t v) {
  store_be16(p.data() + off, v);
}

inline void put32(std::vector<std::byte>& p, std::size_t off,
                  std::uint32_t v) {
  store_be32(p.data() + off, v);
}

inline void put64(std::vector<std::byte>& p, std::size_t off,
                  std::uint64_t v) {
  store_be64(p.data() + off, v);
}

inline void write_fil(std::vector<std::byte>& page, std::uint32_t page_no,
                      std::uint16_t type, std::uint64_t lsn,
                      std::uint32_t space_id = 1) {
  put32(page, kFilPageOffset, page_no);
  put32(page, kFilPagePrev, kFilNull);
  put32(page, kFilPageNext, kFilNull);
  put64(page, kFilPageLsn, lsn);
  put16(page, kFilPageType, type);
  put64(page, kFilPageFileFlushLsn, 0);
  put32(page, kFilPageArchLogNoOrSpaceId, space_id);
}

inline void finalize_page(std::vector<std::byte>& page) {
  const std::uint64_t lsn = load_be64(page.data() + kFilPageLsn);
  const std::size_t end = page.size() - kFilPageDataEnd;
  put32(page, end, 0);  // old checksum (not used by the CRC32 path)
  put32(page, page.size() - 4, static_cast<std::uint32_t>(lsn));
  const std::uint32_t crc =
      innodb_page_crc32c(ByteView(page.data(), page.size()));
  put32(page, kFilPageSpaceOrChecksum, crc);
}

struct ValueSpec {
  bool is_null = false;
  std::uint32_t length = 0;
  bool is_external = false;
  std::uint32_t blob_page = 8;
  std::uint64_t blob_length = 100;
};

struct RecordBuild {
  std::uint32_t origin = 0;
  std::uint32_t data_end = 0;
};

inline RecordBuild append_record(std::vector<std::byte>& page,
                                 std::uint32_t cursor,
                                 const FieldSpec* fields, std::uint32_t field_count,
                                 const ValueSpec* values, std::uint8_t n_owned,
                                 std::uint16_t heap_no) {
  std::uint32_t nullable_count = 0;
  std::uint32_t var_bytes = 0;
  for (std::uint32_t i = 0; i < field_count; ++i) {
    if (fields[i].nullable) ++nullable_count;
    if (!fields[i].is_variable() || values[i].is_null) continue;
    const std::uint32_t len = values[i].length;
    if (fields[i].max_length <= 255u) {
      var_bytes += 1;
    } else if (len <= 127u && !values[i].is_external) {
      var_bytes += 1;
    } else {
      var_bytes += 2;
    }
  }
  const std::uint32_t null_bytes = (nullable_count + 7u) / 8u;
  const std::uint32_t extra = kRecNewExtraBytes + null_bytes + var_bytes;
  const std::uint32_t origin = cursor + extra;

  // Physical body, in field order.
  std::uint32_t body = origin;
  for (std::uint32_t i = 0; i < field_count; ++i) {
    const FieldSpec& f = fields[i];
    const ValueSpec& v = values[i];
    if (v.is_null) continue;
    if (!f.is_variable()) {
      for (std::uint32_t k = 0; k < f.fixed_length; ++k) {
        page[body++] = std::byte((i * 31u + k + 1u) & 0xFFu);
      }
    } else {
      if (v.is_external) {
        put32(page, body, 1);
        put32(page, body + 4, v.blob_page);
        put32(page, body + 8, 38);
        put64(page, body + 12, v.blob_length);
      } else {
        for (std::uint32_t k = 0; k < v.length; ++k) {
          page[body + k] = std::byte((i * 17u + k + 0xA5u) & 0xFFu);
        }
      }
      body += v.length;
    }
  }

  // Null bitmap bytes are immediately below the 5-byte header.
  std::uint32_t nullable_index = 0;
  for (std::uint32_t i = 0; i < field_count; ++i) {
    if (!fields[i].nullable) continue;
    if (values[i].is_null) {
      const std::size_t off = origin - 6u - nullable_index / 8u;
      page[off] |= static_cast<std::byte>(1u << (nullable_index % 8u));
    }
    ++nullable_index;
  }

  // Length array, first field nearest the null bitmap.
  std::uint32_t len_cursor = origin - kRecNewExtraBytes - null_bytes;
  nullable_index = 0;
  for (std::uint32_t i = 0; i < field_count; ++i) {
    if (fields[i].nullable) {
      if (values[i].is_null) {
        ++nullable_index;
        continue;
      }
      ++nullable_index;
    }
    if (!fields[i].is_variable() || values[i].is_null) continue;
    const uint8_t encoded[2] = {};
    std::uint32_t written = 0;
    (void)encoded;
    const bool two_byte = fields[i].max_length > 255u &&
                          (values[i].length > 127u || values[i].is_external);
    if (two_byte) {
      const std::uint8_t high = static_cast<std::uint8_t>(
          0x80u | (values[i].is_external ? 0x40u : 0u) |
          ((values[i].length >> 8) & 0x3Fu));
      const std::uint8_t low =
          static_cast<std::uint8_t>(values[i].length & 0xFFu);
      page[len_cursor - 1] = static_cast<std::byte>(high);
      page[len_cursor - 2] = static_cast<std::byte>(low);
      len_cursor -= 2;
      written = 2;
    } else {
      page[len_cursor - 1] =
          static_cast<std::byte>(static_cast<std::uint8_t>(values[i].length));
      len_cursor -= 1;
      written = 1;
    }
    (void)written;
  }

  // Header: info/n_owned, heap_no/status, next offset (filled later).
  page[origin - 5] = static_cast<std::byte>(n_owned & 0x0Fu);
  put16(page, origin - 4,
        static_cast<std::uint16_t>((heap_no << 3) | kRecStatusOrdinary));
  put16(page, origin - 2, 0);
  return RecordBuild{origin, body};
}

inline std::vector<std::byte> make_index_page(std::uint32_t page_size,
                                              std::uint32_t record_count,
                                              std::uint32_t page_no = 3,
                                              std::uint64_t lsn = 0x1122334455667788ULL) {
  auto page = make_page(page_size);
  write_fil(page, page_no, kPageTypeIndex, lsn, 7);

  // infimum body at 99..106, supremum body at 112..119.
  const char infimum[] = "infimum";
  const char supremum[] = "supremum";
  std::memcpy(page.data() + kPageNewInfimum, infimum, 8);
  std::memcpy(page.data() + kPageNewSupremum, supremum, 8);

  const FieldSpec fields[] = {
      FieldSpec{4, 0, false},
      FieldSpec{0, 255, true},
      FieldSpec{0, 8192, true},
      FieldSpec{8, 0, false},
  };
  constexpr std::uint32_t kFieldCount = 4;

  std::vector<std::uint32_t> origins;
  origins.reserve(record_count);
  std::vector<std::uint8_t> owned(record_count, 0);
  for (std::uint32_t i = 0; i < record_count; ++i) {
    if ((i + 1u) % 4u == 0u) owned[i] = 4;
  }

  std::uint32_t cursor = kPageNewSupremumEnd;
  for (std::uint32_t i = 0; i < record_count; ++i) {
    ValueSpec values[kFieldCount]{};
    values[0] = ValueSpec{false, 4, false, 0, 0};
    if (i % 5u == 4u) {
      values[1].is_null = true;
    } else {
      values[1] = ValueSpec{false, 10u + (i % 20u), false, 0, 0};
    }
    if (i % 11u == 0u) {
      values[2].is_null = true;
    } else if (i % 10u == 0u) {
      values[2] = ValueSpec{false, 20, true, 8, 100};
    } else if (i % 7u == 0u) {
      values[2] = ValueSpec{false, 130, false, 0, 0};
    } else {
      values[2] = ValueSpec{false, 12, false, 0, 0};
    }
    values[3] = ValueSpec{false, 8, false, 0, 0};

    const RecordBuild rb = append_record(page, cursor, fields, kFieldCount,
                                         values, owned[i],
                                         static_cast<std::uint16_t>(i + 2u));
    origins.push_back(rb.origin);
    cursor = rb.data_end;
  }

  const std::uint32_t supremum_owned =
      record_count == 0 ? 1u : ((record_count % 4u == 0u) ? 1u
                                                           : (record_count % 4u) + 1u);

  // Header fields.
  std::uint32_t slots = 2;
  for (std::uint32_t i = 0; i < record_count; ++i) {
    if (owned[i] != 0) ++slots;
  }
  put16(page, kPageHeaderOffset + kPageNDirSlots,
        static_cast<std::uint16_t>(slots));
  put16(page, kPageHeaderOffset + kPageHeapTop,
        static_cast<std::uint16_t>(cursor));
  put16(page, kPageHeaderOffset + kPageNHeap,
        static_cast<std::uint16_t>(kPageHeapCompactFlag |
                                   (record_count + 2)));
  put16(page, kPageHeaderOffset + kPageFree, 0);
  put16(page, kPageHeaderOffset + kPageGarbage, 0);
  put16(page, kPageHeaderOffset + kPageLastInsert, 0);
  put16(page, kPageHeaderOffset + kPageDirection, 1);
  put16(page, kPageHeaderOffset + kPageNDirection, 0);
  put16(page, kPageHeaderOffset + kPageNRecs,
        static_cast<std::uint16_t>(record_count));
  put64(page, kPageHeaderOffset + kPageMaxTrxId, 0);
  put16(page, kPageHeaderOffset + kPageLevel, 0);
  put64(page, kPageHeaderOffset + kPageIndexId, 42);

  // infimum / supremum headers.
  page[kPageNewInfimum - 5] = std::byte(1);
  put16(page, kPageNewInfimum - 4, 2);  // heap 0, status infimum
  put16(page, kPageNewInfimum - 2,
        static_cast<std::uint16_t>(origins.empty() ? 0
                                                    : origins[0] - kPageNewInfimum));
  page[kPageNewSupremum - 5] = static_cast<std::byte>(supremum_owned);
  put16(page, kPageNewSupremum - 4, static_cast<std::uint16_t>((1u << 3) | 3));
  put16(page, kPageNewSupremum - 2, 0);

  // User record next pointers.
  for (std::uint32_t i = 0; i < record_count; ++i) {
    const std::uint32_t next =
        (i + 1u < record_count) ? origins[i + 1u] : kPageNewSupremum;
    put16(page, origins[i] - 2,
          static_cast<std::uint16_t>(next - origins[i]));
  }

  // Page directory, in key order: infimum, group ends, supremum.
  std::vector<std::uint32_t> directory;
  directory.push_back(kPageNewInfimum);
  for (std::uint32_t i = 0; i < record_count; ++i) {
    if (owned[i] != 0) directory.push_back(origins[i]);
  }
  directory.push_back(kPageNewSupremum);
  for (std::uint16_t i = 0; i < directory.size(); ++i) {
    put16(page, page_size - kFilPageDataEnd - 2u * (i + 1u),
          static_cast<std::uint16_t>(directory[i]));
  }

  finalize_page(page);
  return page;
}

inline std::vector<std::byte> make_fsp_page(std::uint32_t page_size,
                                             std::uint32_t file_pages,
                                             std::uint64_t lsn = 0x0102030405060708ULL) {
  auto page = make_page(page_size);
  write_fil(page, 0, kPageTypeFspHdr, lsn, 7);
  const std::uint32_t base = kFspHeaderOffset;
  put32(page, base + kFspSpaceId, 7);
  put32(page, base + kFspNotUsed, 0);
  put32(page, base + kFspSize, file_pages);
  put32(page, base + kFspFreeLimit, file_pages);
  put32(page, base + kFspSpaceFlags, 0);
  put32(page, base + kFspFragNUsed, 0);
  for (std::uint32_t off : {kFspFree, kFspFreeFrag, kFspFullFrag,
                            kFspSegInodesFull, kFspSegInodesFree}) {
    put32(page, base + off + kFlstPrevPage, kFilNull);
    put32(page, base + off + kFlstNextPage, kFilNull);
    put32(page, base + off + kFlstLength, 0);
  }
  put64(page, base + kFspSegId, 1);

  // First extent descriptor is a completely free extent.  Remaining
  // descriptors stay XDES_NOT_INITED.
  const std::uint32_t extent_pages = fsp_extent_pages(page_size);
  const std::uint32_t bitmap_bytes = xdes_bitmap_bytes(page_size);
  put64(page, kFspXdesOffset + kXdesIdOffset, 0);
  put32(page, kFspXdesOffset + kXdesStateOffset, kXdesFree);
  for (std::uint32_t i = 0; i < bitmap_bytes; ++i) {
    page[kFspXdesOffset + kXdesBitmapOffset + i] = std::byte(0x55);
    // 0b01 per page marks a free page; the clean bit is not required by the
    // parser's free-page test.
  }
  (void)extent_pages;

  finalize_page(page);
  return page;
}

inline std::vector<std::byte> make_inode_page(std::uint32_t page_size,
                                               std::uint32_t file_pages,
                                               std::uint64_t lsn = 0x1111222233334444ULL) {
  auto page = make_page(page_size);
  write_fil(page, 2, kPageTypeInode, lsn, 7);
  put32(page, kFilPageData + kFlstPrevPage, kFilNull);
  put32(page, kFilPageData + kFlstNextPage, kFilNull);

  const std::uint32_t base = kFsegInodeOffset;
  put64(page, base + kFsegId, 1);
  put32(page, base + kFsegNotFullNUsed, 0);
  for (std::uint32_t off : {kFsegFree, kFsegNotFull, kFsegFull}) {
    put32(page, base + off + kFlstPrevPage, kFilNull);
    put32(page, base + off + kFlstNextPage, kFilNull);
    put32(page, base + off + kFlstLength, 0);
  }
  put32(page, base + kFsegMagicNOffset, kFsegMagicN);
  for (std::uint32_t i = 0; i < kFsegFragCount; ++i) {
    put32(page, base + kFsegFragArr + i * 4,
          i == 0 ? (file_pages > 5 ? 5 : kFilNull) : kFilNull);
  }
  finalize_page(page);
  return page;
}

}  // namespace psdb::test

#endif  // PSDB_TEST_PAGE_FACTORY_H
