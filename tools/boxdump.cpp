// boxdump: boxstream 库的命令行示例/冒烟工具。
//
// 用法:
//   boxdump <file> [--chunk N] [--max-depth N] [--max-boxes N]
//                  [--max-bytes N] [--max-declared N]
//
// --chunk N 以每 N 字节一个缓冲区的方式构造跨块读取（N=1 即逐字节），
// 用于演示任意边界切块解析。

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

#include "boxstream/boxstream.hpp"

namespace {

class PrintObserver final : public boxstream::IBoxObserver {
 public:
  bool on_box_enter(const boxstream::BoxInfo& box) noexcept override {
    char tag[5];
    box.type.write_printable(tag);
    std::printf("%*s%02u %-4s off=%-10llu hdr=%llu size=%-10llu end=%llu%s%s\n",
                static_cast<int>(box.depth - 1) * 2, "",
                static_cast<unsigned>(box.depth), tag,
                static_cast<unsigned long long>(box.offset),
                static_cast<unsigned long long>(box.header_size),
                static_cast<unsigned long long>(box.declared_size),
                static_cast<unsigned long long>(box.end_offset),
                box.large_size ? " LARGE" : "",
                box.zero_size_resolved ? " ZERO->boundary" : "");
    return true;
  }
};

std::vector<std::byte> read_file(const std::string& path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) {
    std::fprintf(stderr, "boxdump: cannot open '%s'\n", path.c_str());
    std::exit(3);
  }
  const std::streamoff length = file.tellg();
  if (length < 0) {
    std::fprintf(stderr, "boxdump: cannot determine size of '%s'\n", path.c_str());
    std::exit(3);
  }
  std::vector<std::byte> buffer(static_cast<std::size_t>(length));
  if (length > 0) {
    file.seekg(0);
    file.read(reinterpret_cast<char*>(buffer.data()), length);
    if (!file) {
      std::fprintf(stderr, "boxdump: failed reading '%s'\n", path.c_str());
      std::exit(3);
    }
  }
  return buffer;
}

unsigned long long parse_number(const char* text) {
  char* end = nullptr;
  const unsigned long long value = std::strtoull(text, &end, 0);
  if (end == text || *end != '\0') {
    std::fprintf(stderr, "boxdump: invalid number '%s'\n", text);
    std::exit(2);
  }
  return value;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "usage: %s <file> [--chunk N] [--max-depth N] "
                 "[--max-boxes N] [--max-bytes N] [--max-declared N]\n",
                 argv[0]);
    return 2;
  }

  std::string path = argv[1];
  std::size_t chunk_size = 0;
  boxstream::Limits limits;

  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    auto need_value = [&](const char* name) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "boxdump: %s requires a value\n", name);
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--chunk") {
      chunk_size = static_cast<std::size_t>(parse_number(need_value("--chunk")));
    } else if (arg == "--max-depth") {
      limits.max_depth = static_cast<std::uint32_t>(
          parse_number(need_value("--max-depth")));
    } else if (arg == "--max-boxes") {
      limits.max_box_count = parse_number(need_value("--max-boxes"));
    } else if (arg == "--max-bytes") {
      limits.max_total_bytes = parse_number(need_value("--max-bytes"));
    } else if (arg == "--max-declared") {
      limits.max_box_declared_size = parse_number(need_value("--max-declared"));
    } else {
      std::fprintf(stderr, "boxdump: unknown argument '%s'\n", arg.c_str());
      return 2;
    }
  }

  std::vector<std::byte> buffer = read_file(path);
  PrintObserver observer;
  boxstream::ParseOptions options;
  options.limits = limits;
  options.observer = &observer;

  boxstream::ParseReport report;
  std::vector<std::span<const std::byte>> chunks;
  if (chunk_size > 0) {
    for (std::size_t offset = 0; offset < buffer.size(); offset += chunk_size) {
      chunks.emplace_back(buffer.data() + offset,
                          std::min(chunk_size, buffer.size() - offset));
    }
    report = boxstream::parse_chunks(chunks, options);
  } else {
    report = boxstream::parse_buffer(buffer, options);
  }

  std::fprintf(stderr,
               "report: ok=%d boxes=%llu depth=%u consumed=%llu/%llu "
               "extent=%llu\n",
               report.ok() ? 1 : 0,
               static_cast<unsigned long long>(report.boxes_seen),
               report.max_depth_reached,
               static_cast<unsigned long long>(report.bytes_consumed),
               static_cast<unsigned long long>(buffer.size()),
               static_cast<unsigned long long>(report.declared_extent));
  if (!report.ok()) {
    std::fprintf(stderr, "REJECTED at offset %llu depth %u: %s\n",
                 static_cast<unsigned long long>(report.error.offset),
                 report.error.depth,
                 boxstream::to_string(report.error.code));
    return 1;
  }
  return 0;
}
