#include <diraudit/diraudit.hpp>

#include <cstdio>
#include <random>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                     \
  do {                                                                  \
    ++g_checks;                                                         \
    if (!(cond)) {                                                      \
      ++g_failures;                                                     \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                   \
  } while (0)

void put_u32(std::vector<std::byte>& buf, std::size_t at, std::uint32_t v) {
  buf[at] = static_cast<std::byte>((v >> 24) & 0xFF);
  buf[at + 1] = static_cast<std::byte>((v >> 16) & 0xFF);
  buf[at + 2] = static_cast<std::byte>((v >> 8) & 0xFF);
  buf[at + 3] = static_cast<std::byte>(v & 0xFF);
}

struct TableSpec {
  const char* tag;
  std::vector<std::byte> payload;
};

// Builds a well-formed resource: header, sorted records, payloads appended
// in record order. Checksums are computed with the library under test.
std::vector<std::byte> build_resource(const std::vector<TableSpec>& tables) {
  std::vector<std::byte> buf(diraudit::kHeaderSize, std::byte{0});
  put_u32(buf, 0, diraudit::kDefaultMagic);
  put_u32(buf, 4, static_cast<std::uint32_t>(tables.size()));
  buf.resize(diraudit::kHeaderSize + tables.size() * diraudit::kRecordSize,
             std::byte{0});

  std::size_t cursor = buf.size();
  for (std::size_t i = 0; i < tables.size(); ++i) {
    const std::size_t base = diraudit::kHeaderSize + i * diraudit::kRecordSize;
    for (std::size_t t = 0; t < 4; ++t) {
      buf[base + t] = static_cast<std::byte>(tables[i].tag[t]);
    }
    put_u32(buf, base + 4, diraudit::Crc32::of(tables[i].payload));
    put_u32(buf, base + 8, static_cast<std::uint32_t>(cursor));
    put_u32(buf, base + 12,
            static_cast<std::uint32_t>(tables[i].payload.size()));
    buf.insert(buf.end(), tables[i].payload.begin(), tables[i].payload.end());
    cursor += tables[i].payload.size();
  }
  return buf;
}

std::vector<std::byte> bytes_of(std::initializer_list<int> vals) {
  std::vector<std::byte> out;
  for (int v : vals) out.push_back(static_cast<std::byte>(v));
  return out;
}

diraudit::AuditStatus audit(const std::vector<std::byte>& buf,
                            const diraudit::AuditOptions& opts = {}) {
  diraudit::AuditStatus st;
  auto dir = diraudit::Directory::audit(buf, st, opts);
  CHECK(!dir.has_value() == !st.ok());
  return st;
}

void test_valid_directory() {
  auto buf = build_resource({
      {"CMAP", bytes_of({1, 2, 3, 4, 5})},       // length not multiple of 4
      {"GLYF", bytes_of({9, 8, 7, 6})},
      {"HEAD", bytes_of({0xDE, 0xAD, 0xBE, 0xEF, 0x42})},
  });
  diraudit::AuditStatus st;
  auto dir = diraudit::Directory::audit(buf, st);
  CHECK(st.ok());
  CHECK(dir.has_value());
  if (!dir) return;
  CHECK(dir->records().size() == 3);

  const diraudit::TableRecord* glyf = dir->find("GLYF");
  CHECK(glyf != nullptr);
  CHECK(dir->find("NOPE") == nullptr);
  CHECK(dir->find("TOOLONG") == nullptr);
  if (glyf) {
    auto p = dir->payload(*glyf);
    CHECK(p.size() == 4);
    CHECK(p[0] == std::byte{9});
    CHECK(dir->verify_payload(*glyf));
  }
}

void test_truncated_header() {
  std::vector<std::byte> buf(7, std::byte{0});
  CHECK(audit(buf).code == diraudit::AuditError::kTruncatedHeader);
  CHECK(audit({}).code == diraudit::AuditError::kTruncatedHeader);
}

void test_bad_magic() {
  auto buf = build_resource({});
  put_u32(buf, 0, 0xDEADBEEF);
  CHECK(audit(buf).code == diraudit::AuditError::kBadMagic);

  diraudit::AuditOptions opts;
  opts.check_magic = false;
  CHECK(audit(buf, opts).ok());
}

void test_record_table_overflow() {
  auto buf = build_resource({});
  put_u32(buf, 4, 0xFFFFFFFFu);  // 4G records must not wrap the extent math
  CHECK(audit(buf).code == diraudit::AuditError::kRecordTableOverflow);
  put_u32(buf, 4, 3);  // claims 3 records, buffer holds none
  CHECK(audit(buf).code == diraudit::AuditError::kRecordTableOverflow);
}

void test_tags_not_monotonic() {
  auto buf = build_resource({{"GLYF", bytes_of({1})},
                             {"CMAP", bytes_of({2})}});  // descending
  diraudit::AuditStatus st = audit(buf);
  CHECK(st.code == diraudit::AuditError::kTagsNotMonotonic);
  CHECK(st.record_index == 1);

  auto dup = build_resource({{"CMAP", bytes_of({1})},
                             {"CMAP", bytes_of({2})}});  // duplicate
  CHECK(audit(dup).code == diraudit::AuditError::kTagsNotMonotonic);

  diraudit::AuditOptions opts;
  opts.require_sorted_tags = false;
  CHECK(audit(buf, opts).ok());
}

void test_offset_overflow() {
  auto buf = build_resource({{"CMAP", bytes_of({1, 2, 3, 4})}});
  const std::size_t rec = diraudit::kHeaderSize;
  put_u32(buf, rec + 8, 0xFFFFFFF0u);  // offset near the top of the space
  put_u32(buf, rec + 12, 0x40u);       // offset + length wraps 32 bits
  CHECK(audit(buf).code == diraudit::AuditError::kOffsetOverflow);
}

void test_range_out_of_bounds() {
  auto buf = build_resource({{"CMAP", bytes_of({1, 2, 3, 4})}});
  const std::size_t rec = diraudit::kHeaderSize;
  put_u32(buf, rec + 12, 0x1000u);  // length runs past the buffer end
  CHECK(audit(buf).code == diraudit::AuditError::kRangeOutOfBounds);
  put_u32(buf, rec + 12, 4);
  put_u32(buf, rec + 8, 0x00FFFFFFu);  // offset far outside the buffer
  CHECK(audit(buf).code == diraudit::AuditError::kRangeOutOfBounds);
}

void test_range_overlap() {
  auto buf = build_resource({{"CMAP", bytes_of({1, 2, 3, 4})},
                             {"GLYF", bytes_of({5, 6, 7, 8})}});
  const std::size_t rec2 = diraudit::kHeaderSize + diraudit::kRecordSize;
  // Point GLYF two bytes into CMAP's payload.
  const std::uint32_t cmap_off =
      (static_cast<std::uint32_t>(buf[diraudit::kHeaderSize + 8]) << 24) |
      (static_cast<std::uint32_t>(buf[diraudit::kHeaderSize + 9]) << 16) |
      (static_cast<std::uint32_t>(buf[diraudit::kHeaderSize + 10]) << 8) |
      static_cast<std::uint32_t>(buf[diraudit::kHeaderSize + 11]);
  put_u32(buf, rec2 + 8, cmap_off + 2);
  diraudit::AuditStatus st = audit(buf);
  CHECK(st.code == diraudit::AuditError::kRangeOverlap);
  CHECK(st.record_index == 1);

  // Adjacent (touching) intervals are legal.
  put_u32(buf, rec2 + 8, cmap_off + 4);
  diraudit::AuditOptions opts;
  opts.verify_checksums = false;  // checksums no longer match moved payload
  CHECK(audit(buf, opts).ok());
}

void test_checksum_mismatch() {
  auto buf = build_resource({{"CMAP", bytes_of({1, 2, 3, 4})}});
  buf.back() = std::byte{0xFF};  // corrupt the payload
  diraudit::AuditStatus st = audit(buf);
  CHECK(st.code == diraudit::AuditError::kChecksumMismatch);
  CHECK(st.record_index == 0);

  diraudit::AuditOptions opts;
  opts.verify_checksums = false;
  CHECK(audit(buf, opts).ok());
}

void test_incremental_crc_matches_one_shot() {
  std::mt19937_64 rng(12345);
  std::vector<std::byte> data(10001);
  for (auto& b : data) b = static_cast<std::byte>(rng() & 0xFF);

  diraudit::Crc32 inc;
  std::size_t fed = 0;
  while (fed < data.size()) {
    const std::size_t n =
        std::min<std::size_t>(777, data.size() - fed);  // odd segment size
    inc.update(std::span<const std::byte>(data).subspan(fed, n));
    fed += n;
  }
  CHECK(inc.finalize(data.size()) == diraudit::Crc32::of(data));

  // CRC-32 of "123456789" is the canonical 0xCBF43926; finalize(9) pads
  // three zero bytes, matching CRC-32 of "123456789\0\0\0".
  const std::byte digits[] = {
      std::byte{'1'}, std::byte{'2'}, std::byte{'3'},
      std::byte{'4'}, std::byte{'5'}, std::byte{'6'},
      std::byte{'7'}, std::byte{'8'}, std::byte{'9'},
  };
  diraudit::Crc32 crc;
  crc.update(digits);
  CHECK(crc.finalize(9) == 0x77D55834u);

  // Unpadded length (multiple of 4) matches the plain CRC.
  const std::byte eight[] = {
      std::byte{'1'}, std::byte{'2'}, std::byte{'3'}, std::byte{'4'},
      std::byte{'5'}, std::byte{'6'}, std::byte{'7'}, std::byte{'8'},
  };
  diraudit::Crc32 crc8;
  crc8.update(eight);
  CHECK(crc8.finalize(8) == 0x9AE0DAAFu);
}

void test_empty_and_zero_length_tables() {
  auto buf = build_resource({});  // zero tables
  CHECK(audit(buf).ok());

  auto with_empty = build_resource({{"CMAP", {}},
                                    {"GLYF", bytes_of({1, 2})}});
  diraudit::AuditStatus st;
  auto dir = diraudit::Directory::audit(with_empty, st);
  CHECK(st.ok());
  if (dir) {
    const diraudit::TableRecord* cmap = dir->find("CMAP");
    CHECK(cmap != nullptr);
    if (cmap) CHECK(dir->payload(*cmap).empty());
  }
}

void test_fuzz_never_crashes() {
  std::mt19937 rng(0xC0FFEE);

  // Pure random buffers of random sizes.
  for (int iter = 0; iter < 4000; ++iter) {
    std::vector<std::byte> buf(rng() % 256);
    for (auto& b : buf) b = static_cast<std::byte>(rng() & 0xFF);
    diraudit::AuditStatus st;
    auto dir = diraudit::Directory::audit(buf, st);
    (void)dir;
  }

  // Mutations of a valid resource: bit flips and truncations.
  auto valid = build_resource({{"CMAP", bytes_of({1, 2, 3})},
                               {"GLYF", bytes_of({4, 5, 6, 7, 8})},
                               {"HEAD", bytes_of({9})}});
  for (int iter = 0; iter < 4000; ++iter) {
    auto buf = valid;
    const int mutations = 1 + static_cast<int>(rng() % 4);
    for (int m = 0; m < mutations; ++m) {
      buf[rng() % buf.size()] = static_cast<std::byte>(rng() & 0xFF);
    }
    if (rng() % 3 == 0) buf.resize(rng() % (buf.size() + 1));
    diraudit::AuditStatus st;
    auto dir = diraudit::Directory::audit(buf, st);
    if (dir) {
      // If it audited clean, every payload access must be in bounds.
      for (const auto& rec : dir->records()) {
        auto p = dir->payload(rec);
        CHECK(rec.offset + rec.length <= buf.size());
        CHECK(dir->verify_payload(rec));
        (void)p;
      }
    }
  }
}

}  // namespace

int main() {
  test_valid_directory();
  test_truncated_header();
  test_bad_magic();
  test_record_table_overflow();
  test_tags_not_monotonic();
  test_offset_overflow();
  test_range_out_of_bounds();
  test_range_overlap();
  test_checksum_mismatch();
  test_incremental_crc_matches_one_shot();
  test_empty_and_zero_length_tables();
  test_fuzz_never_crashes();

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
