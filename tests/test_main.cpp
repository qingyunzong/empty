#include <algorithm>
#include <bitset>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "page_factory.h"

#include "psdb/crc32c.h"
#include "psdb/fsp.h"
#include "psdb/index_page.h"
#include "psdb/inode.h"
#include "psdb/page.h"
#include "psdb/record.h"
#include "psdb/status.h"

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    ++g_checks;                                                            \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      ++g_failures;                                                        \
    }                                                                      \
  } while (0)

#define CHECK_OK(expr)                                                     \
  do {                                                                     \
    ++g_checks;                                                            \
    const auto _st = (expr);                                               \
    if (!_st.ok()) {                                                       \
      std::fprintf(stderr, "FAIL %s:%d: %s -> %s (off=%u detail=%u)\n",    \
                   __FILE__, __LINE__, #expr, psdb::error_name(_st.code),   \
                   _st.offset, _st.detail);                                \
      ++g_failures;                                                        \
    }                                                                      \
  } while (0)

#define CHECK_ERR(expr, expected)                                          \
  do {                                                                     \
    ++g_checks;                                                            \
    const auto _st = (expr);                                               \
    if (_st.code != (expected)) {                                          \
      std::fprintf(stderr, "FAIL %s:%d: %s -> %s, expected %s\n",          \
                   __FILE__, __LINE__, #expr, psdb::error_name(_st.code),   \
                   psdb::error_name(expected));                             \
      ++g_failures;                                                        \
    }                                                                      \
  } while (0)

using psdb::ByteView;

class XorShift64 {
 public:
  explicit XorShift64(std::uint64_t seed) : state_(seed ? seed : 1) {}
  std::uint64_t next() {
    std::uint64_t x = state_;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    state_ = x;
    return x;
  }
  std::uint32_t next_u32() { return static_cast<std::uint32_t>(next()); }

 private:
  std::uint64_t state_;
};

const psdb::FieldSpec kLayoutFields[] = {
    psdb::FieldSpec{4, 0, false},
    psdb::FieldSpec{0, 255, true},
    psdb::FieldSpec{0, 8192, true},
    psdb::FieldSpec{8, 0, false},
};

psdb::RecordLayout layout() {
  return psdb::RecordLayout{kLayoutFields, 4, psdb::RowFormat::dynamic};
}

struct DecodeSummary {
  std::uint32_t records = 0;
  std::uint32_t nulls = 0;
  std::uint32_t externals = 0;
  std::uint32_t long_varlen = 0;
};

psdb::Status decode_index_records(ByteView page, DecodeSummary& summary) {
  psdb::IndexHeader header{};
  const psdb::Status hs = psdb::parse_index_header(page, header);
  if (!hs.ok()) return hs;

  psdb::DecodeOptions options;
  options.data_limit = header.heap_top;
  options.file_pages = 64;
  options.validate_blob_refs = true;

  std::uint32_t origin = header.infimum;
  std::bitset<65536> visited;
  const std::uint32_t max_steps =
      (static_cast<std::uint32_t>(page.size()) - psdb::kPageData) / 5u + 2u;
  for (std::uint32_t step = 0; step < max_steps; ++step) {
    if (visited.test(origin)) return psdb::status_error(psdb::ErrorCode::record_cycle, origin);
    visited.set(origin);
    psdb::RecordHeader rh{};
    const psdb::Status rs = psdb::parse_record_header(
        page, origin, psdb::RowFormat::dynamic, rh);
    if (!rs.ok()) return rs;
    if (rh.status == psdb::kRecStatusOrdinary ||
        rh.status == psdb::kRecStatusNodePtr) {
      psdb::FieldValue values[4]{};
      psdb::RecordDecodeInfo info{};
      const psdb::Status ds = psdb::decode_record_fields(
          page, origin, layout(), values, 4, options, info);
      if (!ds.ok()) return ds;
      ++summary.records;
      for (const auto& v : values) {
        if (v.is_null) ++summary.nulls;
        if (v.is_external) ++summary.externals;
        if (v.length > 127) ++summary.long_varlen;
      }
    }
    if (rh.next_offset == 0) break;
    const std::int64_t target =
        static_cast<std::int64_t>(origin) + rh.next_offset;
    if (target <= 0 ||
        target + 5 > static_cast<std::int64_t>(header.heap_top)) {
      return psdb::status_error(psdb::ErrorCode::record_out_of_bounds, origin);
    }
    origin = static_cast<std::uint32_t>(target);
  }
  return psdb::status_ok();
}

std::vector<std::uint32_t> first_user_origins(ByteView page,
                                              std::uint32_t want) {
  std::vector<std::uint32_t> result;
  psdb::IndexHeader header{};
  if (!psdb::parse_index_header(page, header).ok()) return result;
  std::uint32_t origin = header.infimum;
  for (std::uint32_t i = 0; i < 512 && result.size() < want; ++i) {
    psdb::RecordHeader rh{};
    if (!psdb::parse_record_header(page, origin, psdb::RowFormat::dynamic, rh).ok()) {
      break;
    }
    if (rh.status == psdb::kRecStatusOrdinary) result.push_back(origin);
    if (rh.next_offset == 0) break;
    const std::int64_t target =
        static_cast<std::int64_t>(origin) + rh.next_offset;
    if (target <= 0) break;
    origin = static_cast<std::uint32_t>(target);
  }
  return result;
}

void test_crc() {
  const char* text = "123456789";
  CHECK(psdb::crc32c(text, 9) == 0xE3069283u);

  const std::uint32_t raw1 =
      psdb::crc32c_raw(0xFFFFFFFFu, text, 4);
  const std::uint32_t raw2 =
      psdb::crc32c_raw(0, text + 4, 5);
  const std::uint32_t combined =
      psdb::crc32c_combine(raw1, raw2, 5) ^ 0xFFFFFFFFu;
  CHECK(combined == 0xE3069283u);

  CHECK(psdb::crc32c_hardware_available());
}

void test_page_checksum_and_trailer() {
  auto page = psdb::test::make_index_page(16384, 12, 3);
  psdb::PageVerification pv{};
  psdb::VerifyOptions options;
  options.expected_page_no = 3;
  CHECK_OK(psdb::verify_page(psdb::test::view(page), options, pv));
  CHECK(pv.checksum_valid);
  CHECK(pv.trailer_lsn_valid);
  CHECK(pv.header.page_type == psdb::kPageTypeIndex);

  // Payload corruption must fail the CRC.
  auto bad = page;
  bad[200] ^= std::byte{0x01};
  CHECK_ERR(psdb::verify_page(psdb::test::view(bad), options, pv),
            psdb::ErrorCode::checksum_mismatch);

  // Trailer sequence mismatch is independent of the CRC (CRC excludes it).
  auto lsn_bad = page;
  psdb::test::put32(lsn_bad, lsn_bad.size() - 4,
                    static_cast<std::uint32_t>(
                        psdb::load_be32(page.data() + psdb::kFilPageLsn) ^ 0x1u));
  CHECK_ERR(psdb::verify_page(psdb::test::view(lsn_bad), options, pv),
            psdb::ErrorCode::trailer_lsn_mismatch);

  auto wrong_no = page;
  psdb::test::put32(wrong_no, psdb::kFilPageOffset, 99);
  CHECK_ERR(psdb::verify_page(psdb::test::view(wrong_no), options, pv),
            psdb::ErrorCode::bad_page_number);

  // A never-written page with a zero checksum can be admitted explicitly.
  auto zero = psdb::test::make_page(16384);
  psdb::VerifyOptions loose;
  loose.allow_zero_checksum = true;
  loose.verify_trailer_lsn = true;
  psdb::test::write_fil(zero, 9, psdb::kPageTypeIndex, 0, 1);
  psdb::test::finalize_page(zero);
  psdb::test::put32(zero, psdb::kFilPageSpaceOrChecksum, 0);
  loose.expected_page_no = 9;
  CHECK_OK(psdb::verify_page(psdb::test::view(zero), loose, pv));
}

void test_fsp_and_xdes() {
  auto page = psdb::test::make_fsp_page(16384, 64);
  psdb::FspHeader header{};
  psdb::XdesPageInfo xdes{};
  CHECK_OK(psdb::validate_fsp_page(psdb::test::view(page), 64, header, xdes));
  CHECK(header.space_id == 7);
  CHECK(header.size == 64);
  CHECK(xdes.free_extents == 1);
  CHECK(xdes.descriptor_count == 256);

  // FREE state with a used page bit is a corrupted extent bitmap.
  auto bad_bitmap = page;
  bad_bitmap[psdb::kFspXdesOffset + psdb::kXdesBitmapOffset] &=
      std::byte{0xFE};
  CHECK_ERR(psdb::validate_xdes_page(psdb::test::view(bad_bitmap), 64, xdes),
            psdb::ErrorCode::corrupt_xdes);

  // Impossible free_limit.
  auto bad_header = page;
  psdb::test::put32(bad_header, psdb::kFspHeaderOffset + psdb::kFspFreeLimit,
                    65);
  CHECK_ERR(psdb::validate_xdes_page(psdb::test::view(bad_header), 64, xdes),
            psdb::ErrorCode::corrupt_fsp_header);
}

void test_inode() {
  auto page = psdb::test::make_inode_page(16384, 64);
  psdb::InodePageInfo info{};
  CHECK_OK(psdb::validate_inode_page(psdb::test::view(page), 64, info));
  CHECK(info.entry_count == 85);
  CHECK(info.initialized_entries == 1);

  auto bad_magic = page;
  psdb::test::put32(bad_magic,
                    psdb::kFsegInodeOffset + psdb::kFsegMagicNOffset, 0);
  CHECK_ERR(psdb::validate_inode_page(psdb::test::view(bad_magic), 64, info),
            psdb::ErrorCode::corrupt_inode);

  auto bad_frag = page;
  psdb::test::put32(bad_frag, psdb::kFsegInodeOffset + psdb::kFsegFragArr, 64);
  CHECK_ERR(psdb::validate_inode_page(psdb::test::view(bad_frag), 64, info),
            psdb::ErrorCode::corrupt_inode);
}

void test_index_walk_and_decode() {
  auto page = psdb::test::make_index_page(16384, 12, 3);
  psdb::IndexPageReport report{};
  CHECK_OK(psdb::validate_index_page(psdb::test::view(page), report));
  CHECK(report.header.n_recs == 12);
  CHECK(report.chain.user_records == 12);
  CHECK(report.chain.acyclic);
  CHECK(report.chain.terminated_at_supremum);
  CHECK(report.matched_slots == report.header.n_dir_slots);
  CHECK(report.owned_sum == 14);

  DecodeSummary summary{};
  CHECK_OK(decode_index_records(psdb::test::view(page), summary));
  CHECK(summary.records == 12);
  CHECK(summary.externals == 1);     // record 10
  CHECK(summary.nulls == 2 + 2);     // names 4,9 and payloads 0,11
  CHECK(summary.long_varlen >= 1);   // record 7 has a 130-byte field
}

void test_index_corruption() {
  auto page = psdb::test::make_index_page(16384, 12, 3);
  const auto origins = first_user_origins(psdb::test::view(page), 4);
  CHECK(origins.size() == 4);

  // Next pointer back into the page header.
  auto header_pointer = page;
  if (!origins.empty()) {
    const std::int32_t rel = 10 - static_cast<std::int32_t>(origins[0]);
    psdb::test::put16(header_pointer, origins[0] - 2,
                      static_cast<std::uint16_t>(rel));
  }
  psdb::IndexPageReport report{};
  CHECK_ERR(psdb::validate_index_page(psdb::test::view(header_pointer), report),
            psdb::ErrorCode::record_out_of_bounds);

  // Two-record cycle.
  auto cycle = page;
  if (origins.size() >= 2) {
    psdb::test::put16(cycle, origins[0] - 2,
                      static_cast<std::uint16_t>(origins[1] - origins[0]));
    psdb::test::put16(cycle, origins[1] - 2,
                      static_cast<std::uint16_t>(origins[0] - origins[1]));
  }
  CHECK_ERR(psdb::validate_index_page(psdb::test::view(cycle), report),
            psdb::ErrorCode::record_cycle);

  // Duplicate directory slot.
  auto duplicate = page;
  std::uint16_t slot1 = 0;
  std::uint16_t slot2 = 0;
  CHECK_OK(psdb::page_directory_slot_value(psdb::test::view(duplicate), 1, slot1));
  CHECK_OK(psdb::page_directory_slot_value(psdb::test::view(duplicate), 2, slot2));
  psdb::test::put16(duplicate,
                    duplicate.size() - 8 - 2u * 2u, slot2);
  CHECK_ERR(psdb::validate_index_page(psdb::test::view(duplicate), report),
            psdb::ErrorCode::bad_page_directory);

  // Last directory slot must converge to supremum.
  auto last = page;
  if (!origins.empty()) {
    psdb::IndexHeader hdr{};
    (void)psdb::parse_index_header(psdb::test::view(last), hdr);
    psdb::test::put16(last, last.size() - 8 - 2u * hdr.n_dir_slots,
                      static_cast<std::uint16_t>(origins[3]));
  }
  CHECK_ERR(psdb::validate_index_page(psdb::test::view(last), report),
            psdb::ErrorCode::bad_page_directory);

  // n_owned of a slot record must be nonzero.
  auto owned = page;
  if (origins.size() >= 4) {
    owned[origins[3] - 5] = std::byte(0);
  }
  CHECK_ERR(psdb::validate_index_page(psdb::test::view(owned), report),
            psdb::ErrorCode::bad_page_directory);

  // PAGE_N_RECS mismatch.
  auto count = page;
  psdb::test::put16(count, psdb::kPageHeaderOffset + psdb::kPageNRecs, 11);
  CHECK_ERR(psdb::validate_index_page(psdb::test::view(count), report),
            psdb::ErrorCode::record_count_mismatch);
}

struct BlobFixture {
  std::vector<std::byte> page;
  std::uint32_t next_page = psdb::kFilNull;
};

psdb::Status blob_reader(void* context, std::uint32_t page_no,
                         ByteView& page_view) noexcept {
  auto* fixture = static_cast<BlobFixture*>(context);
  if (page_no != 8) {
    return psdb::status_error(psdb::ErrorCode::bad_blob_reference, 0, page_no);
  }
  const std::uint32_t next = psdb::load_be32(
      fixture->page.data() + 38 + psdb::kBtrBlobHdrNextPageNo);
  fixture->next_page = next;
  page_view = ByteView(fixture->page.data(), fixture->page.size());
  return psdb::status_ok();
}

void test_blob_chain() {
  BlobFixture fixture;
  fixture.page = psdb::test::make_page(16384);
  psdb::test::write_fil(fixture.page, 8, psdb::kPageTypeBlob,
                        0x0102030405060708ULL, 7);
  psdb::test::put32(fixture.page, 38 + psdb::kBtrBlobHdrPartLen, 100);
  psdb::test::put32(fixture.page, 38 + psdb::kBtrBlobHdrNextPageNo,
                    psdb::kFilNull);

  psdb::BlobRef ref{7, 8, 38, 100};
  psdb::BlobChainInfo info{};
  CHECK_OK(psdb::validate_blob_chain(ref, 16384, 64, &blob_reader, &fixture,
                                     info));
  CHECK(info.pages == 1);
  CHECK(info.bytes == 100);
  CHECK(info.saw_terminator);

  // Self-reference is a cycle and must terminate with an error.
  psdb::test::put32(fixture.page, 38 + psdb::kBtrBlobHdrNextPageNo, 8);
  CHECK_ERR(psdb::validate_blob_chain(ref, 16384, 64, &blob_reader, &fixture,
                                      info),
            psdb::ErrorCode::blob_chain_cycle);
}

void test_sparse_bitmap_layout() {
  // Guard the two-byte varlen encoding used for long and external fields.
  std::uint8_t out[2]{};
  std::uint32_t written = 0;
  CHECK_OK(psdb::encode_var_len_entry(130, false, out, written));
  CHECK(written == 2);
  CHECK(out[0] == 0x80);
  CHECK(out[1] == 130);
  CHECK_OK(psdb::encode_var_len_entry(20, true, out, written));
  CHECK(written == 2);
  CHECK(out[0] == 0xC0);
  CHECK(out[1] == 20);
}

void mutation_campaign(std::uint32_t iterations) {
  std::vector<std::vector<std::byte>> corpus;
  corpus.push_back(psdb::test::make_index_page(16384, 20, 3));
  corpus.push_back(psdb::test::make_fsp_page(16384, 64));
  corpus.push_back(psdb::test::make_inode_page(16384, 64));
  XorShift64 rng(0x123456789ABCDEF0ULL);

  for (std::uint32_t i = 0; i < iterations; ++i) {
    const std::uint32_t kind = static_cast<std::uint32_t>(rng.next() % corpus.size());
    auto page = corpus[kind];
    const std::uint32_t changes = 1 + static_cast<std::uint32_t>(rng.next() % 8);
    for (std::uint32_t c = 0; c < changes; ++c) {
      const std::uint32_t off = static_cast<std::uint32_t>(
          rng.next() % page.size());
      page[off] ^= static_cast<std::byte>(1u << (rng.next() % 8));
    }
    // Half the campaign recomputes the CRC so structurally malformed pages
    // also reach the deep parsers, not only the checksum gate.
    if ((rng.next() & 1u) != 0u) {
      psdb::test::finalize_page(page);
    }

    psdb::PageVerification pv{};
    psdb::VerifyOptions vopts;
    vopts.expected_page_no =
        kind == 0 ? 3u : (kind == 1 ? 0u : 2u);
    vopts.allow_zero_checksum = false;
    const psdb::Status vs =
        psdb::verify_page(psdb::test::view(page), vopts, pv);
    if (kind == 0) {
      psdb::IndexPageReport report{};
      const psdb::Status is =
          psdb::validate_index_page(psdb::test::view(page), report);
      if (is.ok()) {
        DecodeSummary summary{};
        (void)decode_index_records(psdb::test::view(page), summary);
      }
      // Direct decoder fuzz on arbitrary origins, independent of the checksum.
      psdb::FieldValue values[4]{};
      psdb::DecodeOptions dopt;
      std::uint32_t origin =
          static_cast<std::uint32_t>(rng.next() % page.size());
      psdb::RecordDecodeInfo dinfo{};
      (void)psdb::decode_record_fields(psdb::test::view(page), origin, layout(),
                                       values, 4, dopt, dinfo);
    } else if (kind == 1) {
      psdb::FspHeader header{};
      psdb::XdesPageInfo xdes{};
      (void)psdb::validate_fsp_page(psdb::test::view(page), 64, header, xdes);
    } else {
      psdb::InodePageInfo info{};
      (void)psdb::validate_inode_page(psdb::test::view(page), 64, info);
    }
    (void)vs;
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::uint32_t mutation_iterations = 20000;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--iterations") == 0 && i + 1 < argc) {
      mutation_iterations =
          static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (std::strcmp(argv[i], "--mutation-bytes") == 0 && i + 1 < argc) {
      ++i;  // compatibility with the CTest invocation; iterations control size
    }
  }

  test_crc();
  test_page_checksum_and_trailer();
  test_fsp_and_xdes();
  test_inode();
  test_index_walk_and_decode();
  test_index_corruption();
  test_blob_chain();
  test_sparse_bitmap_layout();
  mutation_campaign(mutation_iterations);

  std::printf("checks=%d failures=%d mutations=%u\n", g_checks, g_failures,
              mutation_iterations);
  return g_failures == 0 ? 0 : 1;
}
