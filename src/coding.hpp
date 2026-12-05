#pragma once

#include <cstdint>
#include <string>

namespace mini_blobdb {

// Fixed-width, explicit little-endian binary coding helpers.
void AppendFixed8(std::string* dst, std::uint8_t value);
void AppendFixed16(std::string* dst, std::uint16_t value);
void AppendFixed32(std::string* dst, std::uint32_t value);
void AppendFixed64(std::string* dst, std::uint64_t value);

class SliceReader {
 public:
  SliceReader(const char* data, std::size_t size)
      : data_(data), remaining_(size) {}
  explicit SliceReader(const std::string& input)
      : data_(input.data()), remaining_(input.size()) {}

  bool ReadFixed8(std::uint8_t* out);
  bool ReadFixed16(std::uint16_t* out);
  bool ReadFixed32(std::uint32_t* out);
  bool ReadFixed64(std::uint64_t* out);
  bool ReadBytes(std::size_t length, std::string* out);
  bool Skip(std::size_t length);
  std::size_t remaining() const { return remaining_; }

 private:
  const char* data_;
  std::size_t remaining_;
};

}  // namespace mini_blobdb
