#include "coding.hpp"

#include <cstring>

namespace mini_blobdb {

namespace {

void AppendFixed(std::string* dst, std::uint64_t value, int bytes) {
  for (int i = 0; i < bytes; ++i) {
    const auto shift = static_cast<unsigned>(i * 8);
    dst->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

bool ReadFixed(const char* data, std::uint64_t* value, int bytes) {
  std::uint64_t result = 0;
  for (int i = 0; i < bytes; ++i) {
    const auto byte = static_cast<std::uint64_t>(
        static_cast<unsigned char>(data[i]));
    result |= byte << static_cast<unsigned>(i * 8);
  }
  *value = result;
  return true;
}

}  // namespace

void AppendFixed8(std::string* dst, std::uint8_t value) {
  dst->push_back(static_cast<char>(value));
}

void AppendFixed16(std::string* dst, std::uint16_t value) {
  AppendFixed(dst, value, 2);
}

void AppendFixed32(std::string* dst, std::uint32_t value) {
  AppendFixed(dst, value, 4);
}

void AppendFixed64(std::string* dst, std::uint64_t value) {
  AppendFixed(dst, value, 8);
}

bool SliceReader::ReadFixed8(std::uint8_t* out) {
  if (remaining_ < 1) {
    return false;
  }
  std::uint64_t value = 0;
  ReadFixed(data_, &value, 1);
  *out = static_cast<std::uint8_t>(value);
  data_ += 1;
  remaining_ -= 1;
  return true;
}

bool SliceReader::ReadFixed16(std::uint16_t* out) {
  if (remaining_ < 2) {
    return false;
  }
  std::uint64_t value = 0;
  ReadFixed(data_, &value, 2);
  *out = static_cast<std::uint16_t>(value);
  data_ += 2;
  remaining_ -= 2;
  return true;
}

bool SliceReader::ReadFixed32(std::uint32_t* out) {
  if (remaining_ < 4) {
    return false;
  }
  std::uint64_t value = 0;
  ReadFixed(data_, &value, 4);
  *out = static_cast<std::uint32_t>(value);
  data_ += 4;
  remaining_ -= 4;
  return true;
}

bool SliceReader::ReadFixed64(std::uint64_t* out) {
  if (remaining_ < 8) {
    return false;
  }
  ReadFixed(data_, out, 8);
  data_ += 8;
  remaining_ -= 8;
  return true;
}

bool SliceReader::ReadBytes(std::size_t length, std::string* out) {
  if (remaining_ < length) {
    return false;
  }
  out->assign(data_, length);
  data_ += length;
  remaining_ -= length;
  return true;
}

bool SliceReader::Skip(std::size_t length) {
  if (remaining_ < length) {
    return false;
  }
  data_ += length;
  remaining_ -= length;
  return true;
}

}  // namespace mini_blobdb
