#include "boxstream/parser.hpp"

#include <array>
#include <algorithm>
#include <string_view>
#include <vector>

namespace boxstream {

namespace {

struct Frame {
  BoxInfo box;
};

struct KnownContainer {
  const char tag[5];
  std::uint32_t extra_header;
};

constexpr KnownContainer kKnownContainers[] = {
    // 纯容器
    {"moov", 0}, {"trak", 0}, {"mdia", 0}, {"minf", 0}, {"stbl", 0},
    {"edts", 0}, {"udta", 0}, {"ilst", 0}, {"tref", 0}, {"mvex", 0},
    {"moof", 0}, {"traf", 0}, {"mfra", 0}, {"dinf", 0}, {"dref", 8},
    {"sinf", 0},
    {"schi", 0}, {"iprp", 0}, {"ipco", 0}, {"meco", 0}, {"odrm", 0},
    {"odhe", 0}, {"fiin", 0}, {"paen", 0},
    // FullBox 衍生容器：箱头之后存在固定版本/标志（及计数字段）。
    {"meta", 4},  // version(1) + flags(3)
    {"stsd", 8},  // version(1) + flags(3) + entry_count(4)
};

[[nodiscard]] bool tag_matches(const FourCC& type, const char tag[5]) noexcept {
  return type == FourCC(std::string_view(tag));
}

// 核心迭代解析循环。可能因栈帧 vector 分配抛出 std::bad_alloc，由
// parse_stream 的 noexcept 包装兜底为 AllocationFailure。
ParseReport run_parser(IByteReader& reader, const ParseOptions& options) {
  ParseReport report;
  const Limits& limits = options.limits;

  if (!limits.valid()) {
    report.error = {ErrorCode::InvalidArgument, 0, 0};
    report.completed = false;
    return report;
  }

  const ContainerResolverFn resolver =
      options.resolve_container != nullptr ? options.resolve_container
                                           : &default_resolve_container;

  const std::uint64_t root_end = reader.total_size();

  std::vector<Frame> stack;
  stack.reserve(static_cast<std::size_t>(limits.max_depth) + 1U);

  std::uint64_t boxes_seen = 0;
  std::uint64_t extent_sum = 0;
  std::uint32_t max_depth_reached = 0;

  auto finish_failure = [&](ErrorCode code, std::uint64_t offset,
                             std::uint32_t depth) -> ParseReport {
    report.error = Error{code, offset, depth};
    report.boxes_seen = boxes_seen;
    report.bytes_consumed = reader.position();
    report.declared_extent = extent_sum;
    report.max_depth_reached = max_depth_reached;
    report.completed = false;
    return report;
  };

  for (;;) {
    const std::uint64_t pos = reader.position();

    // 消费完毕的容器帧按内层→外层顺序关闭并触发退出事件。
    while (!stack.empty() && pos >= stack.back().box.end_offset) {
      const BoxInfo exiting = stack.back().box;
      stack.pop_back();
      if (options.observer != nullptr) {
        options.observer->on_box_exit(exiting);
      }
    }

    // 到达根逻辑流边界：整棵树闭环完成。
    if (pos >= root_end) {
      report.error = Error{ErrorCode::Ok, 0, max_depth_reached};
      report.boxes_seen = boxes_seen;
      report.bytes_consumed = pos;
      report.declared_extent = extent_sum;
      report.max_depth_reached = max_depth_reached;
      report.completed = true;
      return report;
    }

    if (pos > limits.max_total_bytes) {
      return finish_failure(ErrorCode::ByteQuotaExceeded, pos,
                            static_cast<std::uint32_t>(stack.size()) + 1U);
    }

    const std::uint32_t depth = static_cast<std::uint32_t>(stack.size()) + 1U;
    if (depth > limits.max_depth) {
      return finish_failure(ErrorCode::DepthLimit, pos, depth);
    }
    if (boxes_seen >= limits.max_box_count) {
      return finish_failure(ErrorCode::BoxCountLimit, pos, depth);
    }

    // 当前待解析箱的合法父区域：根级为整个逻辑流，否则为最近未关闭容器。
    const std::uint64_t parent_end =
        stack.empty() ? root_end : stack.back().box.end_offset;

    // 边界内至少要容下 8 字节通用箱头。显式按父边界检查，绝不读取父容器
    // 声明范围之外的字节——这是“声明长度超出父容器边界”攻击的第一道防线。
    if (parent_end - pos < 8U) {
      return finish_failure(ErrorCode::TruncatedHeader, pos, depth);
    }

    std::array<std::byte, 8> header_bytes{};
    if (!reader.read_exact(8, header_bytes.data())) {
      return finish_failure(ErrorCode::TruncatedHeader, pos, depth);
    }
    const auto* header_raw = reinterpret_cast<const unsigned char*>(header_bytes.data());
    const std::uint32_t size32 = be_u32(header_raw);
    const FourCC type = FourCC::from_bytes(header_raw + 4);

    std::uint64_t header_size = 8;
    std::uint64_t declared_size = size32;
    bool large_size = false;
    bool zero_size = false;

    if (size32 == 1) {
      // 64 位扩展长度：8 字节 largesize 同样必须落在父区域内（合计 16）。
      if (parent_end - pos < 16U) {
        return finish_failure(ErrorCode::TruncatedHeader, pos, depth);
      }
      std::array<std::byte, 8> large_bytes{};
      if (!reader.read_exact(8, large_bytes.data())) {
        return finish_failure(ErrorCode::TruncatedHeader, pos, depth);
      }
      declared_size = be_u64(reinterpret_cast<const unsigned char*>(large_bytes.data()));
      header_size = 16;
      large_size = true;
      // largesize 按规范包含 16 字节箱头；更小的值必然是伪造。
      if (declared_size < 16U) {
        return finish_failure(ErrorCode::InvalidBoxSize, pos, depth);
      }
    } else if (size32 == 0) {
      // size==0：箱延伸到 enclosing region 末尾（见 Limits 说明）。
      zero_size = true;
      if (!limits.zero_size_extends_to_boundary) {
        return finish_failure(ErrorCode::InvalidBoxSize, pos, depth);
      }
    } else if (size32 < 8U) {
      // 普通 32 位长度不可能小于 8 字节箱头（常见于符号位/截断伪造）。
      return finish_failure(ErrorCode::InvalidBoxSize, pos, depth);
    }

    std::uint64_t payload_offset = 0;
    if (checked::add_u64(pos, header_size, payload_offset)) {
      return finish_failure(ErrorCode::IntegerOverflow, pos, depth);
    }

    std::uint64_t box_end = 0;
    if (zero_size) {
      // 前面已保证 parent_end - pos >= 8，减法安全。
      box_end = parent_end;
      declared_size = box_end - pos;
      if (declared_size < header_size) {
        return finish_failure(ErrorCode::InvalidBoxSize, pos, depth);
      }
    } else {
      // 关键：pos + declared 必须做溢出检查，伪造 UINT64 级长度的回绕
      // 会在这里被 IntegerOverflow 拒绝，而不是算出一个小端继续解析。
      if (checked::add_u64(pos, declared_size, box_end)) {
        return finish_failure(ErrorCode::IntegerOverflow, pos, depth);
      }
      if (declared_size < header_size) {
        return finish_failure(ErrorCode::InvalidBoxSize, pos, depth);
      }
    }

    // 强制父子空间包含：箱区间必须是父区域的子区间（无符号比较，
    // 且 box_end 已通过溢出检查）。
    if (box_end > parent_end) {
      return finish_failure(ErrorCode::BoxExceedsParent, pos, depth);
    }

    // 总字节预算与单箱长度配额：在任何载荷跳转/内存操作之前拒绝。
    if (box_end > limits.max_total_bytes) {
      return finish_failure(ErrorCode::ByteQuotaExceeded, pos, depth);
    }
    if (declared_size > limits.max_box_declared_size) {
      return finish_failure(ErrorCode::ByteQuotaExceeded, pos, depth);
    }

    std::uint64_t new_extent_sum = 0;
    if (checked::add_u64(extent_sum, declared_size, new_extent_sum)) {
      return finish_failure(ErrorCode::IntegerOverflow, pos, depth);
    }
    if (new_extent_sum > limits.max_total_declared_bytes) {
      return finish_failure(ErrorCode::ByteQuotaExceeded, pos, depth);
    }

    BoxInfo info;
    info.type = type;
    info.offset = pos;
    info.header_size = header_size;
    info.declared_size = declared_size;
    info.payload_offset = payload_offset;
    info.content_offset = payload_offset;
    info.end_offset = box_end;
    info.depth = depth;
    info.large_size = large_size;
    info.zero_size_resolved = zero_size;

    const ContainerSpec spec = resolver(type, options.resolver_user_data);
    if (spec.is_container) {
      std::uint64_t content_offset = 0;
      if (checked::add_u64(payload_offset, spec.extra_header, content_offset)) {
        return finish_failure(ErrorCode::ContainerHeader, pos, depth);
      }
      if (content_offset > box_end) {
        return finish_failure(ErrorCode::ContainerHeader, pos, depth);
      }
      info.is_container = true;
      info.content_offset = content_offset;
    }

    // 所有结构/配额校验均通过后才计入箱数并通知观察者，保证
    // report.boxes_seen 与 observer.on_box_enter 次数严格一致。
    ++boxes_seen;
    extent_sum = new_extent_sum;
    max_depth_reached = std::max(max_depth_reached, depth);

    if (options.observer != nullptr && !options.observer->on_box_enter(info)) {
      return finish_failure(ErrorCode::ObserverAborted, pos, depth);
    }

    if (info.is_container) {
      // 跳过容器自有固定头（meta/stsd 等），随后压入显式栈帧。
      if (spec.extra_header != 0 && !reader.skip(spec.extra_header)) {
        return finish_failure(ErrorCode::ContainerHeader, pos, depth);
      }
      stack.push_back(Frame{info});
      // 不做递归调用：下一轮循环即在同一栈帧上解析子箱，深度由 vector
      // 大小与 max_depth 双重约束。
    } else {
      // 叶箱：按声明载荷长度一次性跳过（跨任意 chunk 边界）。
      const std::uint64_t payload_length = box_end - payload_offset;
      if (!reader.skip(payload_length)) {
        return finish_failure(ErrorCode::TruncatedPayload, pos, depth);
      }
      if (options.observer != nullptr) {
        options.observer->on_box_exit(info);
      }
    }
  }
}

}  // namespace

ContainerSpec default_resolve_container(FourCC type, void* /*user_data*/) noexcept {
  for (const KnownContainer& known : kKnownContainers) {
    if (tag_matches(type, known.tag)) {
      return ContainerSpec{true, known.extra_header};
    }
  }
  return ContainerSpec{false, 0};
}

ParseReport parse_stream(IByteReader& reader, const ParseOptions& options) noexcept {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
  try {
    return run_parser(reader, options);
  } catch (...) {
    ParseReport report;
    report.error = Error{ErrorCode::AllocationFailure, reader.position(), 0};
    report.completed = false;
    return report;
  }
#else
  // 禁用异常的嵌入式构建中，栈帧分配失败由运行时按其策略处理；
  // 限额已把栈上界限制在 max_depth+1（<=4097 个小帧）。
  return run_parser(reader, options);
#endif
}

ParseReport parse_buffer(std::span<const std::byte> data,
                         const ParseOptions& options) noexcept {
  ChunkSpanReader reader(data);
  return parse_stream(reader, options);
}

ParseReport parse_chunks(std::span<const std::span<const std::byte>> chunks,
                         const ParseOptions& options) noexcept {
  ChunkSpanReader reader(chunks);
  return parse_stream(reader, options);
}

}  // namespace boxstream
