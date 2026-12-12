#pragma once

#include "gpi/graph_property_index.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace gpi::detail {

constexpr std::uint32_t kMaxEncodedString = 512U * 1024U * 1024U;

std::uint32_t crc32Update(std::uint32_t crc, const void* data, std::size_t size);
std::uint32_t crc32Finish(std::uint32_t crc);

void appendU8(std::string& output, std::uint8_t value);
void appendU32(std::string& output, std::uint32_t value);
void appendU64(std::string& output, std::uint64_t value);
void appendString(std::string& output, std::string_view value);
void appendValue(std::string& output, const Value& value);

std::string encodeIndexKey(std::string_view key, const Value& value);

std::uint8_t readU8(const char* data, std::size_t offset);
std::uint32_t readU32(const char* data, std::size_t offset);
std::uint64_t readU64(const char* data, std::size_t offset);

class ByteReader {
public:
    explicit ByteReader(std::string_view data) : data_(data) {}

    bool empty() const noexcept { return position_ >= data_.size(); }
    std::size_t position() const noexcept { return position_; }
    std::size_t remaining() const noexcept { return data_.size() - position_; }

    std::uint8_t readU8();
    std::uint32_t readU32();
    std::uint64_t readU64();
    std::string readString();
    Value readValue();

private:
    std::string_view data_;
    std::size_t position_ = 0;
};

}  // namespace gpi::detail
