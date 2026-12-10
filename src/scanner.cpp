#include "psdb/scanner.h"

#include <algorithm>
#include <cstddef>
#include <vector>

#include "psdb/index_page.h"
#include "psdb/tablespace.h"

namespace psdb {
namespace {

void report(DiagnosticSink sink, void* context, std::uint64_t page_no,
            const Status& status) noexcept {
  if (sink == nullptr) return;
  sink(context, Diagnostic{page_no, status.code, status.offset, status.detail});
}

bool is_checksum_error(ErrorCode c) noexcept {
  return c == ErrorCode::checksum_mismatch;
}

bool is_lsn_error(ErrorCode c) noexcept {
  return c == ErrorCode::trailer_lsn_mismatch;
}

}  // namespace

Status scan_tablespace(const std::string& path, const ScanOptions& options,
                       ScanStats& stats,
                       DiagnosticSink sink, void* sink_context) noexcept {
  stats = ScanStats{};

  Tablespace ts;
  const Status os = ts.open(path, options.page_size);
  if (!os.ok()) return os;

  std::vector<std::byte> buffer(options.page_size);
  const std::uint64_t limit =
      options.max_pages == 0 ? ts.page_count()
                             : std::min<uint64_t>(ts.page_count(), options.max_pages);

  for (std::uint64_t page_no = 0; page_no < limit; ++page_no) {
    const Status rs = ts.read_page(page_no, MutableByteView(buffer.data(),
                                                           buffer.size()));
    if (!rs.ok()) return rs;
    ++stats.pages_seen;
    stats.bytes_seen += options.page_size;

    PageVerification verification{};
    VerifyOptions vopts = options.verify;
    vopts.expected_page_no = static_cast<std::uint32_t>(page_no);
    const ByteView page(buffer.data(), buffer.size());
    const Status vs = verify_page(page, vopts, verification);
    if (!vs.ok()) {
      if (is_checksum_error(vs.code)) {
        ++stats.checksum_failures;
      } else if (is_lsn_error(vs.code)) {
        ++stats.lsn_failures;
      } else {
        ++stats.structural_failures;
      }
      report(sink, sink_context, page_no, vs);
      continue;
    }
    ++stats.pages_valid;

    if (verification.header.page_type == kPageTypeFspHdr &&
        options.validate_fsp_page) {
      ++stats.fsp_pages;
      FspHeader header{};
      XdesPageInfo xdes{};
      const Status fs =
          validate_fsp_page(page, static_cast<std::uint32_t>(ts.page_count()),
                            header, xdes);
      if (!fs.ok()) {
        ++stats.structural_failures;
        report(sink, sink_context, page_no, fs);
      }
    } else if (verification.header.page_type == kPageTypeInode &&
               options.validate_inode_page) {
      ++stats.inode_pages;
      InodePageInfo info{};
      const Status is =
          validate_inode_page(page, static_cast<std::uint32_t>(ts.page_count()),
                              info);
      if (!is.ok()) {
        ++stats.structural_failures;
        report(sink, sink_context, page_no, is);
      }
    } else if (verification.header.page_type == kPageTypeIndex &&
               options.validate_index_pages) {
      ++stats.index_pages;
      IndexPageReport report_page{};
      const Status is = validate_index_page(page, report_page);
      if (!is.ok()) {
        ++stats.structural_failures;
        report(sink, sink_context, page_no, is);
      } else {
        ++stats.index_pages_valid;
        stats.index_records += report_page.chain.user_records;
      }
    }
  }

  return status_ok();
}

}  // namespace psdb
