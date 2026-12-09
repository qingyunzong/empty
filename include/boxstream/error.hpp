#pragma once

#include <cstdint>

namespace boxstream {

// 结构化解析失败的分类错误码。所有拒绝路径都必须落到其中一个枚举值，
// 不允许通过异常或越界访问逃逸（核心解析路径不抛异常）。
enum class ErrorCode : std::uint16_t {
  Ok = 0,
  TruncatedHeader,        // 8/16 字节箱头在父容器边界或源缓冲内不完整
  TruncatedPayload,       // 声明的载荷字节在切块源中不可读
  InvalidBoxSize,         // size 字段非法（小于箱头、largesize 过小等）
  IntegerOverflow,        // 长度/偏移/配额累加发生 64 位回绕
  BoxExceedsParent,       // 声明箱结束位置超出父容器（或根）边界
  DepthLimit,             // 嵌套深度超过 Limits::max_depth
  BoxCountLimit,           // 箱数量超过 Limits::max_box_count
  ByteQuotaExceeded,      // 单箱长度/累计配额/总字节上限被突破
  ContainerHeader,        // 容器附加头（如 meta 的 4 字节、stsd 的 8 字节）越界
  ReaderFailure,          // 底层 IByteReader 读取失败
  InvalidArgument,        // 调用参数非法（如空 reader、限额矛盾）
  ObserverAborted,        // 观察者主动要求中止
  AllocationFailure       // 内部栈帧分配失败（兜底，正常限额下不会发生）
};

[[nodiscard]] inline const char* to_string(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::Ok: return "ok";
    case ErrorCode::TruncatedHeader: return "truncated box header";
    case ErrorCode::TruncatedPayload: return "truncated box payload";
    case ErrorCode::InvalidBoxSize: return "invalid box size";
    case ErrorCode::IntegerOverflow: return "integer overflow in length arithmetic";
    case ErrorCode::BoxExceedsParent: return "box declared extent exceeds parent boundary";
    case ErrorCode::DepthLimit: return "nesting depth limit exceeded";
    case ErrorCode::BoxCountLimit: return "box count limit exceeded";
    case ErrorCode::ByteQuotaExceeded: return "byte quota exceeded";
    case ErrorCode::ContainerHeader: return "container extra header out of bounds";
    case ErrorCode::ReaderFailure: return "byte reader failure";
    case ErrorCode::InvalidArgument: return "invalid parser argument";
    case ErrorCode::ObserverAborted: return "aborted by observer";
    case ErrorCode::AllocationFailure: return "internal allocation failure";
  }
  return "unknown error";
}

// 解析结果中的错误详情。刻意不使用 std::string，保证热路径与嵌入式场景
// 下错误上报不产生堆分配。
struct Error {
  ErrorCode code = ErrorCode::Ok;
  std::uint64_t offset = 0;  // 检测到错误时的绝对流偏移（箱头起点或当前游标）
  std::uint32_t depth = 0;   // 出错时的嵌套深度（根级箱为 1）

  [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::Ok; }
};

}  // namespace boxstream
