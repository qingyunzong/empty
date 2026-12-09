// 最小嵌入示例：演示跨任意边界切块、自定义限额与观察者统计。
// 编译后运行，期望解析一段合成的 moov/trak 嵌套流并输出结果。

#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <span>
#include <vector>

#include "boxstream/boxstream.hpp"

namespace {

void put_u32(std::vector<std::byte>& out, std::uint32_t value) {
  out.push_back(static_cast<std::byte>((value >> 24) & 0xFFu));
  out.push_back(static_cast<std::byte>((value >> 16) & 0xFFu));
  out.push_back(static_cast<std::byte>((value >> 8) & 0xFFu));
  out.push_back(static_cast<std::byte>(value & 0xFFu));
}

void put_tag(std::vector<std::byte>& out, const char tag[4]) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<std::byte>(static_cast<unsigned char>(tag[i])));
  }
}

std::vector<std::byte> box(const char tag[4],
                           const std::vector<std::byte>& payload) {
  std::vector<std::byte> out;
  put_u32(out, static_cast<std::uint32_t>(8 + payload.size()));
  put_tag(out, tag);
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

class DepthObserver final : public boxstream::IBoxObserver {
 public:
  bool on_box_enter(const boxstream::BoxInfo& info) noexcept override {
    ++boxes;
    max_depth = std::max(max_depth, info.depth);
    return true;
  }
  int boxes = 0;
  std::uint32_t max_depth = 0;
};

}  // namespace

int main() {
  const std::vector<std::byte> mdhd = box("mdhd", std::vector<std::byte>(24));
  const std::vector<std::byte> mdia_box = box("mdia", mdhd);
  const std::vector<std::byte> tkhd = box("tkhd", std::vector<std::byte>(64));

  std::vector<std::byte> trak_payload;
  trak_payload.insert(trak_payload.end(), tkhd.begin(), tkhd.end());
  trak_payload.insert(trak_payload.end(), mdia_box.begin(), mdia_box.end());
  const std::vector<std::byte> trak_box = box("trak", trak_payload);
  const std::vector<std::byte> moov = box("moov", trak_box);

  // 把同一段逻辑流切成 3 个任意边界块（切点故意落在箱头中间）。
  const std::size_t cut1 = 3;
  const std::size_t cut2 = moov.size() - 5;
  const std::vector<std::span<const std::byte>> chunks = {
      std::span<const std::byte>(moov.data(), cut1),
      std::span<const std::byte>(moov.data() + cut1, cut2 - cut1),
      std::span<const std::byte>(moov.data() + cut2, moov.size() - cut2)};

  boxstream::Limits limits;
  limits.max_depth = 8;
  limits.max_box_count = 64;
  DepthObserver observer;
  boxstream::ParseOptions options;
  options.limits = limits;
  options.observer = &observer;

  const boxstream::ParseReport report = boxstream::parse_chunks(chunks, options);
  std::printf("example: ok=%d boxes=%llu observer=%d max_depth=%u consumed=%llu/%zu\n",
              report.ok() ? 1 : 0,
              static_cast<unsigned long long>(report.boxes_seen),
              observer.boxes, observer.max_depth,
              static_cast<unsigned long long>(report.bytes_consumed),
              moov.size());
  if (!report.ok()) {
    std::fprintf(stderr, "rejected: %s at offset %llu\n",
                 boxstream::to_string(report.error.code),
                 static_cast<unsigned long long>(report.error.offset));
    return 1;
  }
  return observer.boxes == static_cast<int>(report.boxes_seen) ? 0 : 1;
}
