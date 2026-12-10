#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "page_factory.h"
#include "psdb/index_page.h"
#include "psdb/page.h"
#include "psdb/record.h"

namespace {

const psdb::FieldSpec kFields[] = {
    psdb::FieldSpec{4, 0, false},
    psdb::FieldSpec{0, 255, true},
    psdb::FieldSpec{0, 8192, true},
    psdb::FieldSpec{8, 0, false},
};

psdb::RecordLayout layout() {
  return psdb::RecordLayout{kFields, 4, psdb::RowFormat::dynamic};
}

struct DecodeTotals {
  std::uint64_t lengths = 0;
  std::uint64_t externals = 0;
  std::uint64_t nulls = 0;
};

psdb::Status decode_all(psdb::ByteView page, const psdb::IndexHeader& header,
                        DecodeTotals& totals) {
  psdb::DecodeOptions options;
  options.data_limit = header.heap_top;
  options.file_pages = 64;
  options.validate_blob_refs = true;

  std::uint32_t origin = header.infimum;
  std::uint32_t steps = 0;
  while (origin != 0 && steps++ < 4096) {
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
      totals.lengths += info.data_end - origin;
      totals.externals += values[2].is_external ? 1u : 0u;
      totals.nulls += values[1].is_null ? 1u : 0u;
    }
    if (rh.next_offset == 0) break;
    const std::int64_t target =
        static_cast<std::int64_t>(origin) + rh.next_offset;
    if (target <= 0) return psdb::status_error(psdb::ErrorCode::record_out_of_bounds);
    origin = static_cast<std::uint32_t>(target);
  }
  return psdb::status_ok();
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t pages = 200000;
  std::uint32_t records = 48;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--pages") == 0 && i + 1 < argc) {
      pages = std::strtoull(argv[++i], nullptr, 10);
    } else if (std::strcmp(argv[i], "--records") == 0 && i + 1 < argc) {
      records = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    }
  }

  auto page = psdb::test::make_index_page(16384, records, 3);
  const psdb::ByteView page_view(page.data(), page.size());
  const psdb::VerifyOptions vopts{true, true, true, true, 3};
  const psdb::IndexHeader parsed = [&] {
    psdb::IndexHeader h{};
    if (!psdb::parse_index_header(page_view, h).ok()) {
      std::fprintf(stderr, "benchmark page did not parse\n");
      std::exit(2);
    }
    return h;
  }();

  // Warm caches, branch predictors and CRC dispatch.
  DecodeTotals totals{};
  for (std::uint32_t i = 0; i < 2000; ++i) {
    psdb::PageVerification pv{};
    (void)psdb::verify_page(page_view, vopts, pv);
    psdb::IndexPageReport report{};
    (void)psdb::validate_index_page(page_view, report);
    (void)decode_all(page_view, parsed, totals);
  }

  const auto start = std::chrono::steady_clock::now();
  for (std::uint64_t i = 0; i < pages; ++i) {
    psdb::PageVerification pv{};
    const psdb::Status vs = psdb::verify_page(page_view, vopts, pv);
    if (!vs.ok()) {
      std::fprintf(stderr, "benchmark verify failed: %s\n",
                   psdb::error_name(vs.code));
      return 2;
    }
    psdb::IndexPageReport report{};
    const psdb::Status is = psdb::validate_index_page(page_view, report);
    if (!is.ok()) {
      std::fprintf(stderr, "benchmark index validation failed: %s\n",
                   psdb::error_name(is.code));
      return 2;
    }
    (void)decode_all(page_view, parsed, totals);
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;
  const double seconds =
      std::chrono::duration_cast<std::chrono::duration<double>>(elapsed).count();
  const double pps = seconds > 0 ? static_cast<double>(pages) / seconds : 0.0;

  std::printf(
      "pages=%llu records_per_page=%u elapsed=%.3fs pages_per_sec=%.0f "
      "MiB_per_sec=%.1f\n",
      static_cast<unsigned long long>(pages), records, seconds, pps,
      pps * 16384.0 / (1024.0 * 1024.0));
  std::printf("accumulated_lengths=%llu externals=%llu nulls=%llu\n",
              static_cast<unsigned long long>(totals.lengths),
              static_cast<unsigned long long>(totals.externals),
              static_cast<unsigned long long>(totals.nulls));
  return 0;
}
