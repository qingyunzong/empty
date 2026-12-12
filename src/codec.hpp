#pragma once

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace metric_downsample::codec {

class Writer {
 public:
  void put_u8(std::uint8_t value) { buffer_.push_back(value); }

  void put_u32(std::uint32_t value) {
    put_bytes(&value, sizeof(value));
  }

  void put_u64(std::uint64_t value) { put_bytes(&value, sizeof(value)); }

  void put_i64(std::int64_t value) {
    std::uint64_t bits;
    std::memcpy(&bits, &value, sizeof(value));
    put_u64(bits);
  }

  void put_string(std::string_view value) {
    put_u64(value.size());
    buffer_.insert(buffer_.end(), value.data(), value.data() + value.size());
  }

  void put_bytes(const void* data, std::size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    buffer_.insert(buffer_.end(), bytes, bytes + size);
  }

  const std::vector<std::uint8_t>& data() const noexcept { return buffer_; }
  std::vector<std::uint8_t> take() { return std::move(buffer_); }

 private:
  std::vector<std::uint8_t> buffer_;
};

class Reader {
 public:
  Reader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}
  explicit Reader(const std::vector<std::uint8_t>& buffer)
      : data_(buffer.data()), size_(buffer.size()) {}

  bool read_u8(std::uint8_t& value) { return read_bytes(&value, 1); }

  bool read_u32(std::uint32_t& value) {
    return read_bytes(&value, sizeof(value));
  }

  bool read_u64(std::uint64_t& value) {
    return read_bytes(&value, sizeof(value));
  }

  bool read_i64(std::int64_t& value) {
    std::uint64_t bits = 0;
    if (!read_u64(bits)) return false;
    std::memcpy(&value, &bits, sizeof(value));
    return true;
  }

  bool read_string(std::string& value) {
    std::uint64_t length = 0;
    if (!read_u64(length)) return false;
    if (length > remaining()) return false;
    value.assign(reinterpret_cast<const char*>(data_ + offset_),
                  static_cast<std::size_t>(length));
    offset_ += static_cast<std::size_t>(length);
    return true;
  }

  bool read_bytes(void* destination, std::size_t size) {
    if (size > remaining()) return false;
    std::memcpy(destination, data_ + offset_, size);
    offset_ += size;
    return true;
  }

  std::size_t remaining() const noexcept { return size_ - offset_; }
  bool eof() const noexcept { return offset_ == size_; }

 private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t offset_ = 0;
};

}  // namespace metric_downsample::codec
