#ifndef PSDB_SCANNER_H
#define PSDB_SCANNER_H

#include <cstdint>
#include <string>

#include "psdb/fsp.h"
#include "psdb/inode.h"
#include "psdb/page.h"
#include "psdb/status.h"

namespace psdb {

struct Diagnostic {
  std::uint64_t page_no = 0;
  ErrorCode code = ErrorCode::ok;
  std::uint32_t offset = 0;
  std::uint32_t detail = 0;
};

using DiagnosticSink = void (*)(void* context, const Diagnostic& diagnostic);

struct ScanOptions {
  std::uint32_t page_size = 16384;
  VerifyOptions verify{};
  bool validate_index_pages = true;
  bool validate_fsp_page = true;
  bool validate_inode_page = true;
  /// 0 means scan the whole file.
  std::uint64_t max_pages = 0;
};

struct ScanStats {
  std::uint64_t pages_seen = 0;
  std::uint64_t pages_valid = 0;
  std::uint64_t checksum_failures = 0;
  std::uint64_t lsn_failures = 0;
  std::uint64_t structural_failures = 0;
  std::uint64_t index_pages = 0;
  std::uint64_t index_pages_valid = 0;
  std::uint64_t index_records = 0;
  std::uint64_t fsp_pages = 0;
  std::uint64_t inode_pages = 0;
  std::uint64_t bytes_seen = 0;
};

[[nodiscard]] Status scan_tablespace(const std::string& path,
                                     const ScanOptions& options,
                                     ScanStats& stats,
                                     DiagnosticSink sink = nullptr,
                                     void* sink_context = nullptr) noexcept;

}  // namespace psdb

#endif  // PSDB_SCANNER_H
