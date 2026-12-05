#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace srtp {

// Non-owning view over a read-only byte buffer.
class ByteView {
public:
  ByteView() = default;
  ByteView(const uint8_t* data, std::size_t size) : data_(data), size_(size) {}
  template <std::size_t N>
  ByteView(const uint8_t (&array)[N]) : data_(array), size_(N) {}
  template <std::size_t N>
  ByteView(const std::array<uint8_t, N>& array)
      : data_(array.data()), size_(N) {}
  ByteView(const std::vector<uint8_t>& bytes)
      : data_(bytes.empty() ? nullptr : bytes.data()), size_(bytes.size()) {}
  ByteView(const std::string& text)
      : data_(reinterpret_cast<const uint8_t*>(text.data())), size_(text.size()) {}

  const uint8_t* data() const { return data_; }
  std::size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  const uint8_t& operator[](std::size_t index) const { return data_[index]; }

private:
  const uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
};

// Non-owning view over a writable byte buffer.
class MutableByteView {
public:
  MutableByteView() = default;
  MutableByteView(uint8_t* data, std::size_t size) : data_(data), size_(size) {}
  template <std::size_t N>
  MutableByteView(uint8_t (&array)[N]) : data_(array), size_(N) {}
  MutableByteView(std::vector<uint8_t>& bytes)
      : data_(bytes.empty() ? nullptr : bytes.data()), size_(bytes.size()) {}

  uint8_t* data() const { return data_; }
  std::size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  uint8_t& operator[](std::size_t index) const { return data_[index]; }

private:
  uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
};

inline uint16_t loadBe16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) |
                               static_cast<uint16_t>(p[1]));
}

inline uint32_t loadBe32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

inline uint64_t loadBe48(const uint8_t* p) {
  uint64_t value = 0;
  for (int i = 0; i < 6; ++i) {
    value = (value << 8) | static_cast<uint64_t>(p[i]);
  }
  return value;
}

inline uint64_t loadBe64(const uint8_t* p) {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value = (value << 8) | static_cast<uint64_t>(p[i]);
  }
  return value;
}

inline void storeBe16(uint8_t* p, uint16_t value) {
  p[0] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  p[1] = static_cast<uint8_t>(value & 0xFFu);
}

inline void storeBe32(uint8_t* p, uint32_t value) {
  p[0] = static_cast<uint8_t>((value >> 24) & 0xFFu);
  p[1] = static_cast<uint8_t>((value >> 16) & 0xFFu);
  p[2] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  p[3] = static_cast<uint8_t>(value & 0xFFu);
}

inline void storeBe48(uint8_t* p, uint64_t value) {
  for (int i = 5; i >= 0; --i) {
    p[i] = static_cast<uint8_t>((value >> (8 * (5 - i))) & 0xFFu);
  }
}

// Constant-time byte comparison. Returns true iff the buffers are equal.
inline bool constantTimeEqual(const uint8_t* a, const uint8_t* b, std::size_t length) {
  uint8_t diff = 0;
  for (std::size_t i = 0; i < length; ++i) {
    diff = static_cast<uint8_t>(diff ^ static_cast<uint8_t>(a[i] ^ b[i]));
  }
  return diff == 0;
}

inline std::string toHex(ByteView bytes) {
  static const char kDigits[] = "0123456789abcdef";
  std::string result;
  result.resize(bytes.size() * 2);
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    result[2 * i] = kDigits[(bytes[i] >> 4) & 0x0Fu];
    result[2 * i + 1] = kDigits[bytes[i] & 0x0Fu];
  }
  return result;
}

// Decodes a hex string. Whitespace and a leading 0x/0X prefix are ignored;
// malformed input or an odd number of nibbles yields an empty vector.
inline std::vector<uint8_t> hexDecode(const std::string& text) {
  std::vector<uint8_t> out;
  int highNibble = -1;
  std::size_t start = 0;
  if (text.size() >= 2 && text[0] == '0' &&
      (text[1] == 'x' || text[1] == 'X')) {
    start = 2;
  }
  for (std::size_t index = start; index < text.size(); ++index) {
    const char ch = text[index];
    int nibble = -1;
    if (ch >= '0' && ch <= '9') nibble = ch - '0';
    else if (ch >= 'a' && ch <= 'f') nibble = ch - 'a' + 10;
    else if (ch >= 'A' && ch <= 'F') nibble = ch - 'A' + 10;
    else if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') continue;
    else return {};
    if (highNibble < 0) {
      highNibble = nibble;
    } else {
      out.push_back(static_cast<uint8_t>((highNibble << 4) | nibble));
      highNibble = -1;
    }
  }
  if (highNibble >= 0) return {};
  return out;
}

}  // namespace srtp
