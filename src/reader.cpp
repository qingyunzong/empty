#include "wasmval/reader.hpp"

#include <climits>
#include <cstring>

namespace wasmval {

Reader::Reader(const std::uint8_t* data, std::size_t size)
    : begin_(data), current_(data), end_(data + size) {}

Reader::Reader(ByteView view)
    : begin_(view.data), current_(view.data), end_(view.data + view.size) {}

std::size_t Reader::position() const {
    return static_cast<std::size_t>(current_ - begin_);
}

std::size_t Reader::remaining() const {
    return static_cast<std::size_t>(end_ - current_);
}

ByteView Reader::remainingView() const {
    return ByteView(current_, remaining());
}

bool Reader::ok() const {
    return error_.empty();
}

const std::string& Reader::error() const {
    return error_;
}

std::size_t Reader::errorOffset() const {
    return error_offset_;
}

void Reader::fail(const std::string& message) {
    failAt(position(), message);
}

void Reader::failAt(std::size_t offset, const std::string& message) {
    if (error_.empty()) {
        error_ = message;
        error_offset_ = offset;
    }
}

bool Reader::readByte(std::uint8_t& value) {
    if (current_ >= end_) {
        fail("unexpected end of bytecode");
        return false;
    }
    value = *current_++;
    return true;
}

bool Reader::readFixedU32(std::uint32_t& value) {
    value = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        std::uint8_t byte = 0;
        if (!readByte(byte)) {
            return false;
        }
        value |= static_cast<std::uint32_t>(byte) << shift;
    }
    return true;
}

bool Reader::readFixedU64(std::uint64_t& value) {
    value = 0;
    for (unsigned shift = 0; shift < 64; shift += 8) {
        std::uint8_t byte = 0;
        if (!readByte(byte)) {
            return false;
        }
        value |= static_cast<std::uint64_t>(byte) << shift;
    }
    return true;
}

bool Reader::readBytes(std::size_t count, ByteView& value) {
    if (count > remaining()) {
        fail("unexpected end of bytecode");
        return false;
    }
    value = ByteView(current_, count);
    current_ += count;
    return true;
}

bool Reader::readU32Leb128(std::uint32_t& value) {
    std::uint64_t decoded = 0;
    unsigned shift = 0;

    for (unsigned byte_index = 0; byte_index < 5; ++byte_index) {
        std::uint8_t byte = 0;
        if (!readByte(byte)) {
            return false;
        }

        const std::uint64_t chunk = static_cast<std::uint64_t>(byte & 0x7Fu);
        decoded |= chunk << shift;

        if ((byte & 0x80u) == 0) {
            if (byte_index == 4 && (chunk & static_cast<std::uint64_t>(~0x0Fu)) != 0) {
                fail("unsigned LEB128 value exceeds u32 range");
                return false;
            }
            value = static_cast<std::uint32_t>(decoded);
            return true;
        }
        shift += 7;
    }

    fail("unterminated u32 LEB128 integer");
    return false;
}

bool Reader::readU64Leb128(std::uint64_t& value) {
    std::uint64_t decoded = 0;
    unsigned shift = 0;

    for (unsigned byte_index = 0; byte_index < 10; ++byte_index) {
        std::uint8_t byte = 0;
        if (!readByte(byte)) {
            return false;
        }

        const std::uint64_t chunk = static_cast<std::uint64_t>(byte & 0x7Fu);
        decoded |= chunk << shift;

        if ((byte & 0x80u) == 0) {
            if (byte_index == 9 && chunk > 1u) {
                fail("unsigned LEB128 value exceeds u64 range");
                return false;
            }
            value = decoded;
            return true;
        }
        shift += 7;
    }

    fail("unterminated u64 LEB128 integer");
    return false;
}

bool Reader::readS32Leb128(std::int32_t& value) {
    std::uint64_t bits = 0;
    unsigned shift = 0;
    std::uint8_t last_byte = 0;

    for (unsigned byte_index = 0; byte_index < 5; ++byte_index) {
        std::uint8_t byte = 0;
        if (!readByte(byte)) {
            return false;
        }
        last_byte = byte;
        bits |= static_cast<std::uint64_t>(byte & 0x7Fu) << shift;

        if ((byte & 0x80u) == 0) {
            if ((last_byte & 0x40u) != 0) {
                bits |= ~static_cast<std::uint64_t>(0) << (shift + 7u);
            }

            std::int64_t wide = 0;
            std::memcpy(&wide, &bits, sizeof(wide));
            if (wide < INT32_MIN || wide > INT32_MAX) {
                fail("signed LEB128 value exceeds s32 range");
                return false;
            }
            value = static_cast<std::int32_t>(wide);
            return true;
        }
        shift += 7;
    }

    fail("unterminated s32 LEB128 integer");
    return false;
}

bool Reader::readS64Leb128(std::int64_t& value) {
    std::uint64_t bits = 0;
    unsigned shift = 0;
    std::uint8_t last_byte = 0;

    for (unsigned byte_index = 0; byte_index < 10; ++byte_index) {
        std::uint8_t byte = 0;
        if (!readByte(byte)) {
            return false;
        }
        last_byte = byte;
        bits |= static_cast<std::uint64_t>(byte & 0x7Fu) << shift;

        if ((byte & 0x80u) == 0) {
            const unsigned sign_shift = shift + 7u;
            if ((last_byte & 0x40u) != 0 && sign_shift < 64u) {
                bits |= ~static_cast<std::uint64_t>(0) << sign_shift;
            }

            std::memcpy(&value, &bits, sizeof(value));
            return true;
        }
        shift += 7;
    }

    fail("unterminated s64 LEB128 integer");
    return false;
}

bool readValueType(Reader& reader, Type& type) {
    std::uint8_t byte = 0;
    if (!reader.readByte(byte)) {
        return false;
    }

    switch (static_cast<Type>(byte)) {
    case Type::I32:
    case Type::I64:
    case Type::F32:
    case Type::F64:
    case Type::FuncRef:
    case Type::ExternRef:
        type = static_cast<Type>(byte);
        return true;
    case Type::Unknown:
        break;
    }

    reader.failAt(reader.position(), "invalid WebAssembly value type");
    return false;
}

} // namespace wasmval
