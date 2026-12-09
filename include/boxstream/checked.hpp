#pragma once

#include <cstdint>

namespace boxstream::checked {

// 所有长度/偏移运算都经过这里的饱和/溢出检查，杜绝伪造 64 位扩展长度
// 导致的加法回绕（例如 pos + largesize 回绕成小值后绕过边界校验）。

// 返回 true 表示发生无符号溢出，此时 result 未定义（调用方不得使用）。
[[nodiscard]] constexpr bool add_u64(std::uint64_t a, std::uint64_t b,
                                       std::uint64_t& result) noexcept {
  result = a + b;
  return result < a;
}

[[nodiscard]] constexpr bool add_u32(std::uint32_t a, std::uint32_t b,
                                     std::uint32_t& result) noexcept {
  result = a + b;
  return result < a;
}

// 仅在不溢出时返回 a + b，否则返回 false。
[[nodiscard]] constexpr bool try_add_u64(std::uint64_t a, std::uint64_t b,
                                         std::uint64_t& result) noexcept {
  return !add_u64(a, b, result);
}

// 安全的“区间包含”判断：[start, start + length) 是否落在 [bound_base,
// bound_end) 内。所有加法均做溢出检查。
[[nodiscard]] constexpr bool range_within(std::uint64_t start,
                                          std::uint64_t length,
                                          std::uint64_t bound_base,
                                          std::uint64_t bound_end) noexcept {
  std::uint64_t range_end = 0;
  if (add_u64(start, length, range_end)) {
    return false;
  }
  return start >= bound_base && range_end <= bound_end;
}

}  // namespace boxstream::checked
