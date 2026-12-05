#include "sstable/byte_utils.h"

#include <array>
#include <cstring>
#include <limits>

namespace sstable {

int CompareBytes(ByteSlice left, ByteSlice right) {
  const size_t common = std::min(left.size(), right.size());
  for (size_t i = 0; i < common; ++i) {
    const unsigned char left_byte = static_cast<unsigned char>(left[i]);
    const unsigned char right_byte = static_cast<unsigned char>(right[i]);
    if (left_byte != right_byte) {
      return left_byte < right_byte ? -1 : 1;
    }
  }
  if (left.size() == right.size()) return 0;
  return left.size() < right.size() ? -1 : 1;
}

uint16_t DecodeFixed16LE(const uint8_t* data) {
  return static_cast<uint16_t>(data[0]) |
         static_cast<uint16_t>(static_cast<uint16_t>(data[1]) << 8);
}

uint32_t DecodeFixed32LE(const uint8_t* data) {
  return static_cast<uint32_t>(data[0]) |
         (static_cast<uint32_t>(data[1]) << 8) |
         (static_cast<uint32_t>(data[2]) << 16) |
         (static_cast<uint32_t>(data[3]) << 24);
}

uint64_t DecodeFixed64LE(const uint8_t* data) {
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<uint64_t>(data[i]) << (8 * i);
  }
  return value;
}

void EncodeFixed16LE(uint8_t* data, uint16_t value) {
  data[0] = static_cast<uint8_t>(value & 0x00ffu);
  data[1] = static_cast<uint8_t>((value >> 8) & 0x00ffu);
}

void EncodeFixed32LE(uint8_t* data, uint32_t value) {
  data[0] = static_cast<uint8_t>(value & 0xffu);
  data[1] = static_cast<uint8_t>((value >> 8) & 0xffu);
  data[2] = static_cast<uint8_t>((value >> 16) & 0xffu);
  data[3] = static_cast<uint8_t>((value >> 24) & 0xffu);
}

void EncodeFixed64LE(uint8_t* data, uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    data[i] = static_cast<uint8_t>((value >> (8 * i)) & 0xffu);
  }
}

void AppendFixed16LE(std::string* output, uint16_t value) {
  char bytes[2];
  EncodeFixed16LE(reinterpret_cast<uint8_t*>(bytes), value);
  output->append(bytes, sizeof(bytes));
}

void AppendFixed32LE(std::string* output, uint32_t value) {
  char bytes[4];
  EncodeFixed32LE(reinterpret_cast<uint8_t*>(bytes), value);
  output->append(bytes, sizeof(bytes));
}

void AppendFixed64LE(std::string* output, uint64_t value) {
  char bytes[8];
  EncodeFixed64LE(reinterpret_cast<uint8_t*>(bytes), value);
  output->append(bytes, sizeof(bytes));
}

size_t Varint32Size(uint32_t value) {
  size_t size = 1;
  while (value >= 0x80u) {
    value >>= 7;
    ++size;
  }
  return size;
}

void AppendVarint32(std::string* output, uint32_t value) {
  while (value >= 0x80u) {
    output->push_back(static_cast<char>((value & 0x7fu) | 0x80u));
    value >>= 7;
  }
  output->push_back(static_cast<char>(value));
}

bool ReadVarint32(const uint8_t* data, size_t remaining, uint32_t* value,
                  size_t* bytes_read) {
  uint64_t result = 0;
  for (size_t i = 0; i < 5; ++i) {
    if (i >= remaining) return false;
    const uint8_t byte = data[i];
    result |= static_cast<uint64_t>(byte & 0x7fu) * (uint64_t(1) << (7 * i));
    if ((byte & 0x80u) == 0) {
      if (result > std::numeric_limits<uint32_t>::max()) return false;
      *value = static_cast<uint32_t>(result);
      *bytes_read = i + 1;
      return true;
    }
  }
  return false;
}

bool ReadVarint32(ByteSlice input, size_t* position, uint32_t* value) {
  if (position == nullptr || value == nullptr || *position >= input.size()) {
    return false;
  }
  size_t bytes_read = 0;
  const uint8_t* data =
      reinterpret_cast<const uint8_t*>(input.data() + *position);
  if (!ReadVarint32(data, input.size() - *position, value, &bytes_read)) {
    return false;
  }
  *position += bytes_read;
  return true;
}

uint32_t Crc32c(ByteSlice data) {
  static const std::array<uint32_t, 256> table = [] {
    std::array<uint32_t, 256> generated{};
    for (uint32_t i = 0; i < generated.size(); ++i) {
      uint32_t crc = i;
      for (int bit = 0; bit < 8; ++bit) {
        const uint32_t low_bit = crc & 1u;
        crc >>= 1;
        if (low_bit != 0) crc ^= 0x82F63B78u;
      }
      generated[i] = crc;
    }
    return generated;
  }();

  uint32_t crc = 0xffffffffu;
  for (char raw_byte : data) {
    const uint32_t byte = static_cast<uint32_t>(static_cast<uint8_t>(raw_byte));
    crc = table[(crc ^ byte) & 0xffu] ^ (crc >> 8);
  }
  return crc ^ 0xffffffffu;
}

}  // namespace sstable
