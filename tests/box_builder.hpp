#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "boxstream/boxstream.hpp"

namespace boxtest {

using Bytes = std::vector<std::byte>;

inline void append_u32_be(Bytes& out, std::uint32_t value) {
  out.push_back(static_cast<std::byte>((value >> 24) & 0xFFu));
  out.push_back(static_cast<std::byte>((value >> 16) & 0xFFu));
  out.push_back(static_cast<std::byte>((value >> 8) & 0xFFu));
  out.push_back(static_cast<std::byte>(value & 0xFFu));
}

inline void append_u64_be(Bytes& out, std::uint64_t value) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<std::byte>((value >> shift) & 0xFFu));
  }
}

inline void append_tag(Bytes& out, const char tag[4]) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<std::byte>(static_cast<unsigned char>(tag[i])));
  }
}

inline Bytes raw_header(std::uint32_t size_field, const char tag[4]) {
  Bytes header;
  header.reserve(8);
  append_u32_be(header, size_field);
  append_tag(header, tag);
  return header;
}

// 标准盒：size 字段按 8 + payload 长度自动填写（要求可放入 u32）。
inline Bytes make_box(const char tag[4], const Bytes& payload) {
  const std::uint64_t total = 8ULL + payload.size();
  Bytes out;
  out.reserve(static_cast<std::size_t>(total));
  append_u32_be(out, static_cast<std::uint32_t>(total));
  append_tag(out, tag);
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

inline Bytes make_leaf(const char tag[4], std::size_t payload_size,
                      std::uint8_t fill = 0xAB) {
  Bytes payload(payload_size, static_cast<std::byte>(fill));
  return make_box(tag, payload);
}

// 容器盒：拼接若干子盒，并可选在子箱区域前插入固定附加头字节
// （meta=4、stsd=8 等）。
inline Bytes make_container(const char tag[4],
                            const std::vector<Bytes>& children,
                            std::uint32_t extra_header = 0,
                            std::uint8_t extra_fill = 0) {
  Bytes payload;
  payload.reserve(extra_header);
  payload.insert(payload.end(), extra_header, static_cast<std::byte>(extra_fill));
  for (const Bytes& child : children) {
    payload.insert(payload.end(), child.begin(), child.end());
  }
  return make_box(tag, payload);
}

// 畸形盒：显式指定 32 位 size 字段（可小于 8、超大、0/1 哨兵等），
// rest 为类型之后追加的原始字节（largesize 或任意载荷）。
inline Bytes make_raw_box(std::uint32_t size_field, const char tag[4],
                          const Bytes& rest) {
  Bytes out = raw_header(size_field, tag);
  out.insert(out.end(), rest.begin(), rest.end());
  return out;
}

// 64 位扩展长度盒：size32=1，largesize 由调用方任意指定（含回绕攻击值），
// tail 为 largesize 之后的载荷字节。
inline Bytes make_large_box(const char tag[4], std::uint64_t largesize,
                            const Bytes& tail = {}) {
  Bytes rest;
  rest.reserve(8 + tail.size());
  append_u64_be(rest, largesize);
  rest.insert(rest.end(), tail.begin(), tail.end());
  return make_raw_box(1, tag, rest);
}

inline Bytes concat(std::initializer_list<Bytes> parts) {
  Bytes out;
  std::size_t total = 0;
  for (const Bytes& part : parts) {
    total += part.size();
  }
  out.reserve(total);
  for (const Bytes& part : parts) {
    out.insert(out.end(), part.begin(), part.end());
  }
  return out;
}

// 在给定切点把连续缓冲切成两段（切点 0..size），返回可直接传给
// parse_chunks 的 span 数组（视图指向 original）。
inline std::array<std::span<const std::byte>, 2> split_two(
    const Bytes& original, std::size_t cut) {
  return std::array<std::span<const std::byte>, 2>{
      std::span<const std::byte>(original.data(), cut),
      std::span<const std::byte>(original.data() + cut, original.size() - cut)};
}

// 按固定块大小切块，返回拥有视图的 vector（视图指向 original）。
inline std::vector<std::span<const std::byte>> split_fixed(
    const Bytes& original, std::size_t chunk_size) {
  std::vector<std::span<const std::byte>> chunks;
  if (original.empty()) {
    chunks.push_back({});
    return chunks;
  }
  for (std::size_t offset = 0; offset < original.size();
       offset += chunk_size) {
    const std::size_t len =
        std::min(chunk_size, original.size() - offset);
    chunks.emplace_back(original.data() + offset, len);
  }
  return chunks;
}

// 测试用容器分类器：在默认 ISO 表之外，把随机/自定义标签当作无附加头容器。
inline boxstream::ContainerSpec test_resolve_container(
    boxstream::FourCC type, void* /*user_data*/) noexcept {
  boxstream::ContainerSpec spec =
      boxstream::default_resolve_container(type, nullptr);
  if (spec.is_container) {
    return spec;
  }
  if (type == boxstream::FourCC("cntr") ||
      type == boxstream::FourCC("nest") ||
      type == boxstream::FourCC("c000")) {
    return boxstream::ContainerSpec{true, 0};
  }
  return boxstream::ContainerSpec{false, 0};
}

// 统计观察者：记录进入/退出次数与退出深度序列。
class CountingObserver final : public boxstream::IBoxObserver {
 public:
  bool on_box_enter(const boxstream::BoxInfo& box) noexcept override {
    ++enters;
    enter_depths.push_back(box.depth);
    boxes.push_back(box);
    last_type = box.type;
    return true;
  }
  void on_box_exit(const boxstream::BoxInfo& box) noexcept override {
    ++exits;
    exit_depths.push_back(box.depth);
  }

  std::uint64_t enters = 0;
  std::uint64_t exits = 0;
  std::vector<std::uint32_t> enter_depths;
  std::vector<std::uint32_t> exit_depths;
  std::vector<boxstream::BoxInfo> boxes;
  boxstream::FourCC last_type{};
};

}  // namespace boxtest
