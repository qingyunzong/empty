#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace boxstream {

// 字节源抽象。解析器只依赖该接口，因此同一套迭代逻辑既可读取连续缓冲，
// 也可读取任意切分的缓冲区链（网络分块、 scatter-gather、环形缓冲等）。
class IByteReader {
 public:
  virtual ~IByteReader() = default;

  // 当前绝对偏移（从逻辑流起点计）。
  [[nodiscard]] virtual std::uint64_t position() const noexcept = 0;

  // 逻辑流总长度；未知长度时返回 UINT64_MAX。
  [[nodiscard]] virtual std::uint64_t total_size() const noexcept = 0;

  // 从当前位置精确读取 n 字节到 dst 并前进游标。若剩余字节不足则返回
  // false 且游标保持在调用前位置（便于错误偏移定位）。n 可为 0。
  virtual bool read_exact(std::size_t n, std::byte* dst) noexcept = 0;

  // 不复制数据，直接前进 n 字节（跳过箱载荷）。不足时返回 false 且
  // 游标保持不变。
  virtual bool skip(std::uint64_t n) noexcept = 0;
};

// 大端解码工具（ISO BMFF 全部使用 network byte order）。
[[nodiscard]] inline std::uint16_t be_u16(const unsigned char* p) noexcept {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) |
                                    static_cast<std::uint16_t>(p[1]));
}

[[nodiscard]] inline std::uint32_t be_u32(const unsigned char* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24) |
         (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) |
         static_cast<std::uint32_t>(p[3]);
}

[[nodiscard]] inline std::uint64_t be_u64(const unsigned char* p) noexcept {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value = (value << 8) | static_cast<std::uint64_t>(p[i]);
  }
  return value;
}

// 基于“缓冲区跨度序列”的读取器：每个 chunk 可以是任意大小、任意边界，
// 读取多字节整数或跳过跨度时自动跨 chunk 拼接，调用方无需关心边界。
//
// 该类不拥有底层内存（span 为非 owning 视图），生命周期由调用方保证；
// 所有方法均为 noexcept，且不做任何堆分配。
class ChunkSpanReader final : public IByteReader {
 public:
  // chunks 必须按逻辑顺序排列；空 span 元素会被跳过。
  explicit ChunkSpanReader(std::span<const std::span<const std::byte>> chunks) noexcept
      : chunks_(chunks) {
    for (const auto& chunk : chunks_) {
      total_ += static_cast<std::uint64_t>(chunk.size());
    }
    advance_to_first_nonempty();
  }

  // 单个连续缓冲区的便捷构造。
  explicit ChunkSpanReader(std::span<const std::byte> buffer) noexcept
      : single_(buffer), chunks_(std::span<const std::span<const std::byte>>{&single_, 1}) {
    total_ = static_cast<std::uint64_t>(buffer.size());
    advance_to_first_nonempty();
  }

  [[nodiscard]] std::uint64_t position() const noexcept override { return pos_; }
  [[nodiscard]] std::uint64_t total_size() const noexcept override { return total_; }
  [[nodiscard]] std::uint64_t remaining() const noexcept { return total_ - pos_; }

  bool read_exact(std::size_t n, std::byte* dst) noexcept override {
    if (n == 0) {
      return true;
    }
    if (static_cast<std::uint64_t>(n) > remaining()) {
      return false;
    }
    std::size_t wanted = n;
    std::byte* out = dst;
    while (wanted > 0) {
      const auto& chunk = chunks_[chunk_index_];
      const std::size_t avail = chunk.size() - offset_in_chunk_;
      const std::size_t take = wanted < avail ? wanted : avail;
      std::memcpy(out, chunk.data() + offset_in_chunk_, take);
      out += take;
      wanted -= take;
      move_cursor(static_cast<std::uint64_t>(take));
    }
    return true;
  }

  bool skip(std::uint64_t n) noexcept override {
    if (n == 0) {
      return true;
    }
    if (n > remaining()) {
      return false;
    }
    std::uint64_t wanted = n;
    while (wanted > 0) {
      const auto& chunk = chunks_[chunk_index_];
      const std::uint64_t avail =
          static_cast<std::uint64_t>(chunk.size()) - offset_in_chunk_;
      const std::uint64_t take = wanted < avail ? wanted : avail;
      move_cursor(take);
      wanted -= take;
    }
    return true;
  }

 private:
  void advance_to_first_nonempty() noexcept {
    while (chunk_index_ < chunks_.size() && chunks_[chunk_index_].empty()) {
      ++chunk_index_;
      offset_in_chunk_ = 0;
    }
  }

  // 调用前保证 take <= 当前 chunk 剩余且总量不越界。
  void move_cursor(std::uint64_t take) noexcept {
    offset_in_chunk_ += static_cast<std::size_t>(take);
    pos_ += take;
    const auto& chunk = chunks_[chunk_index_];
    if (offset_in_chunk_ == chunk.size()) {
      ++chunk_index_;
      offset_in_chunk_ = 0;
      while (chunk_index_ < chunks_.size() && chunks_[chunk_index_].empty()) {
        ++chunk_index_;
      }
    }
  }

  std::span<const std::byte> single_;
  std::span<const std::span<const std::byte>> chunks_;
  std::size_t chunk_index_ = 0;
  std::size_t offset_in_chunk_ = 0;
  std::uint64_t pos_ = 0;
  std::uint64_t total_ = 0;
};

}  // namespace boxstream
