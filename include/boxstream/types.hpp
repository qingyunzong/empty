#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "boxstream/error.hpp"

namespace boxstream {

// ISO BMFF 四字符箱类型（FourCC）。按网络字节序原样保存 4 个字符，
// 例如 "moov"、"trak"；允许包含非可打印字节（畸形流）。
struct FourCC {
  char value[4] = {'\0', '\0', '\0', '\0'};

  constexpr FourCC() = default;

  // 仅接受恰好 4 字符的字符串视图；构造畸形输入时调用方应直接使用
  // from_bytes()。
  constexpr explicit FourCC(std::string_view tag) {
    if (tag.size() == 4) {
      value[0] = tag[0];
      value[1] = tag[1];
      value[2] = tag[2];
      value[3] = tag[3];
    }
  }

  [[nodiscard]] static constexpr FourCC from_bytes(const unsigned char* p) noexcept {
    FourCC tag;
    tag.value[0] = static_cast<char>(p[0]);
    tag.value[1] = static_cast<char>(p[1]);
    tag.value[2] = static_cast<char>(p[2]);
    tag.value[3] = static_cast<char>(p[3]);
    return tag;
  }

  [[nodiscard]] constexpr std::string_view view() const noexcept {
    return std::string_view(value, 4);
  }

  [[nodiscard]] constexpr bool operator==(const FourCC& other) const noexcept {
    return value[0] == other.value[0] && value[1] == other.value[1] &&
           value[2] == other.value[2] && value[3] == other.value[3];
  }

  [[nodiscard]] constexpr bool operator!=(const FourCC& other) const noexcept {
    return !(*this == other);
  }

  // 写入调试用的可打印形式：不可打印字节替换为 '.'，out 至少 5 字节。
  constexpr void write_printable(char out[5]) const noexcept {
    for (int i = 0; i < 4; ++i) {
      const unsigned char c = static_cast<unsigned char>(value[i]);
      out[i] = (c >= 0x20 && c < 0x7f) ? static_cast<char>(c) : '.';
    }
    out[4] = '\0';
  }
};

// 解析安全配额。所有上限都在读取/跳转之前强制校验，因此伪造的超大长度
// 会在 O(1) 时间内被拒绝，不会触发大块分配或递归下钻。
struct Limits {
  // 最大嵌套深度；根级箱深度为 1。超过即拒绝。硬上限 4096，防止配置错误。
  std::uint32_t max_depth = 48;

  // 单次解析允许经过的箱总数（含叶箱与容器）。
  std::uint64_t max_box_count = 200'000;

  // 逻辑流总字节预算：解析游标不得越过该绝对值。
  std::uint64_t max_total_bytes = 256ULL * 1024 * 1024;  // 256 MiB

  // 单个箱声明长度（含箱头）上限，针对伪造 64 位长度的第一道闸门。
  std::uint64_t max_box_declared_size = 256ULL * 1024 * 1024;

  // 所有箱声明长度之和的配额（按声明区间累加，溢出即拒）。
  std::uint64_t max_total_declared_bytes = 512ULL * 1024 * 1024;

  // size 字段为 0 时，按 ISO 语义本应延伸到文件尾；在受父容器边界约束的
  // 网关解析中，默认将其解析为“延伸到当前 enclosing region 末尾”，
  // 保证游标单调前进且不越界。置 false 则直接拒绝 size==0。
  bool zero_size_extends_to_boundary = true;

  // 校验配置本身是否合法；非法配置返回 InvalidArgument。
  [[nodiscard]] bool valid() const noexcept {
    return max_depth >= 1 && max_depth <= 4096 && max_box_count >= 1 &&
           max_total_bytes >= 8 && max_box_declared_size >= 16 &&
           max_total_declared_bytes >= max_box_declared_size;
  }
};

// 一个已通过头部与包含关系校验的箱的完整几何信息（绝对偏移）。
struct BoxInfo {
  FourCC type;                    // 箱类型
  std::uint64_t offset = 0;       // 箱头起始绝对偏移
  std::uint64_t header_size = 8;  // 8（普通）或 16（largesize）
  std::uint64_t declared_size = 0;// 解析后的总长度（含箱头；size==0 已解析为边界长度）
  std::uint64_t payload_offset = 0;  // 载荷起始（箱头之后）
  std::uint64_t content_offset = 0;  // 子箱区域起始（载荷 + 容器附加头）
  std::uint64_t end_offset = 0;      // 箱的排他结束偏移
  std::uint32_t depth = 1;        // 根级箱 = 1
  bool large_size = false;        // 使用了 64 位 largesize
  bool zero_size_resolved = false;// 原始 size==0，已按边界解析
  bool is_container = false;      // 本次解析是否将其作为容器下钻
};

// 容器解析结果：is_container=true 时迭代器压栈并从
// payload_offset + extra_header 处继续解析子箱。
struct ContainerSpec {
  bool is_container = false;
  std::uint32_t extra_header = 0;  // 容器自有固定头字节数（meta=4, stsd=8）
};

// 容器分类回调（无捕获函数指针，避免 std::function 分配）。
using ContainerResolverFn = ContainerSpec (*)(FourCC type, void* user_data) noexcept;

// 解析事件观察者。回调只做观测/统计，不参与安全判定；返回 false 可提前
// 中止解析（报告错误码 ObserverAborted 由调用方自行解释）。
class IBoxObserver {
 public:
  virtual ~IBoxObserver() = default;

  // 箱头校验、包含关系与配额检查全部通过后触发，此时解析器尚未移动到
  // 载荷/子区。返回 false 中止解析。
  virtual bool on_box_enter(const BoxInfo& box) noexcept {
    (void)box;
    return true;
  }

  // 箱的全部子箱处理完毕（或叶箱跳过后）触发，顺序为内层先于外层。
  virtual void on_box_exit(const BoxInfo& box) noexcept { (void)box; }
};

struct ParseOptions {
  Limits limits{};
  ContainerResolverFn resolve_container = nullptr;  // nullptr => default_resolve_container
  void* resolver_user_data = nullptr;
  IBoxObserver* observer = nullptr;
};

// 解析报告。status.code == Ok 表示整个逻辑流被完整、闭环地消费；
// 否则 error 给出首个拒绝点。
struct ParseReport {
  Error error{};
  std::uint64_t boxes_seen = 0;    // 通过校验并进入的箱数
  std::uint64_t bytes_consumed = 0;// 解析结束时游标绝对位置
  std::uint64_t declared_extent = 0; // 累加的声明长度
  std::uint32_t max_depth_reached = 0;
  bool completed = false;         // 是否正常到达根边界

  [[nodiscard]] bool ok() const noexcept { return error.ok() && completed; }
};

}  // namespace boxstream
