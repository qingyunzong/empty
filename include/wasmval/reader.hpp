#pragma once

#include "wasmval/types.hpp"

#include <cstdint>
#include <string>

namespace wasmval {

class Reader {
public:
    Reader(const std::uint8_t* data, std::size_t size);
    explicit Reader(ByteView view);

    std::size_t position() const;
    std::size_t remaining() const;
    ByteView remainingView() const;
    bool ok() const;
    const std::string& error() const;
    std::size_t errorOffset() const;

    void fail(const std::string& message);
    void failAt(std::size_t offset, const std::string& message);

    bool readByte(std::uint8_t& value);
    bool readFixedU32(std::uint32_t& value);
    bool readFixedU64(std::uint64_t& value);
    bool readBytes(std::size_t count, ByteView& value);
    bool readU32Leb128(std::uint32_t& value);
    bool readU64Leb128(std::uint64_t& value);
    bool readS32Leb128(std::int32_t& value);
    bool readS64Leb128(std::int64_t& value);

private:
    const std::uint8_t* begin_;
    const std::uint8_t* current_;
    const std::uint8_t* end_;
    std::string error_;
    std::size_t error_offset_ = 0;
};

bool readValueType(Reader& reader, Type& type);

} // namespace wasmval
