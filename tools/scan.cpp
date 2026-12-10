#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "psdb/page.h"
#include "psdb/scanner.h"

namespace {

struct SinkState {
  std::uint32_t shown = 0;
  std::uint32_t limit = 20;
};

void diagnostic_sink(void* context, const psdb::Diagnostic& d) {
  auto* state = static_cast<SinkState*>(context);
  if (state->shown >= state->limit) return;
  ++state->shown;
  std::printf("page=%llu error=%s offset=%u detail=%u\n",
              static_cast<unsigned long long>(d.page_no),
              psdb::error_name(d.code), d.offset, d.detail);
}

void usage() {
  std::fprintf(stderr,
               "usage: psdb_scan FILE [--page-size N] [--limit N] "
               "[--no-checksum] [--no-index]\n");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    usage();
    return 2;
  }

  psdb::ScanOptions options;
  options.verify.verify_checksum = true;
  options.verify.verify_trailer_lsn = true;
  std::string path;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--page-size") == 0 && i + 1 < argc) {
      options.page_size =
          static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (std::strcmp(argv[i], "--limit") == 0 && i + 1 < argc) {
      options.max_pages = std::strtoull(argv[++i], nullptr, 10);
    } else if (std::strcmp(argv[i], "--no-checksum") == 0) {
      options.verify.verify_checksum = false;
    } else if (std::strcmp(argv[i], "--no-index") == 0) {
      options.validate_index_pages = false;
    } else if (argv[i][0] != '-') {
      path = argv[i];
    } else {
      usage();
      return 2;
    }
  }
  if (path.empty()) {
    usage();
    return 2;
  }

  psdb::ScanStats stats{};
  SinkState sink{};
  const psdb::Status st =
      psdb::scan_tablespace(path, options, stats, &diagnostic_sink, &sink);
  if (!st.ok()) {
    std::fprintf(stderr, "scan failed: %s offset=%u detail=%u\n",
                 psdb::error_name(st.code), st.offset, st.detail);
    return 2;
  }

  std::printf("file=%s page_size=%u\n", path.c_str(), options.page_size);
  std::printf("pages=%llu valid=%llu bytes=%llu\n",
              static_cast<unsigned long long>(stats.pages_seen),
              static_cast<unsigned long long>(stats.pages_valid),
              static_cast<unsigned long long>(stats.bytes_seen));
  std::printf(
      "checksum_failures=%llu lsn_failures=%llu structural_failures=%llu\n",
      static_cast<unsigned long long>(stats.checksum_failures),
      static_cast<unsigned long long>(stats.lsn_failures),
      static_cast<unsigned long long>(stats.structural_failures));
  std::printf("index_pages=%llu index_valid=%llu index_records=%llu\n",
              static_cast<unsigned long long>(stats.index_pages),
              static_cast<unsigned long long>(stats.index_pages_valid),
              static_cast<unsigned long long>(stats.index_records));
  std::printf("fsp_pages=%llu inode_pages=%llu\n",
              static_cast<unsigned long long>(stats.fsp_pages),
              static_cast<unsigned long long>(stats.inode_pages));

  return (stats.checksum_failures + stats.lsn_failures +
                  stats.structural_failures ==
              0)
             ? 0
             : 1;
}
