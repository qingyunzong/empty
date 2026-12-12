#include "coding.hpp"

#include <array>
#include <cstring>
#include <limits>
#include <utility>

namespace gpi {

bool Value::asBool() const {
    if (type_ != ValueType::Bool || payload_.size() != 1) {
        throw GpiError("property value is not a boolean");
    }
    return payload_[0] != 0;
}

std::int64_t Value::asInt64() const {
    if (type_ != ValueType::Int64 || payload_.size() != 8) {
        throw GpiError("property value is not an int64");
    }
    std::uint64_t bits = 0;
    for (char byte : payload_) {
        bits = (bits << 8) | static_cast<std::uint8_t>(byte);
    }
    return static_cast<std::int64_t>(bits);
}

double Value::asDouble() const {
    if (type_ != ValueType::Double || payload_.size() != 8) {
        throw GpiError("property value is not a double");
    }
    std::uint64_t bits = 0;
    for (char byte : payload_) {
        bits = (bits << 8) | static_cast<std::uint8_t>(byte);
    }
    return std::bit_cast<double>(bits);
}

const std::string& Value::asString() const {
    if (type_ != ValueType::String) {
        throw GpiError("property value is not a string");
    }
    return payload_;
}

const std::string& Value::asBytes() const {
    if (type_ != ValueType::Bytes) {
        throw GpiError("property value is not bytes");
    }
    return payload_;
}

std::string Value::canonical() const {
    std::string result;
    result.reserve(payload_.size() + 1);
    result.push_back(static_cast<char>(type_));
    result.append(payload_);
    return result;
}

bool Value::operator==(const Value& other) const {
    return type_ == other.type_ && payload_ == other.payload_;
}

}  // namespace gpi

namespace gpi::detail {

namespace {

std::array<std::uint32_t, 256> makeCrcTable() {
    std::array<std::uint32_t, 256> table{};
        for (std::uint32_t i = 0; i < table.size(); ++i) {
            std::uint32_t crc = i;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1U) ? (0x82f63b78U ^ (crc >> 1)) : (crc >> 1);
            }
            table[i] = crc;
        }
    return table;
}

const std::array<std::uint32_t, 256> kCrcTable = makeCrcTable();

#if defined(__x86_64__) && defined(__GNUC__)
#include <nmmintrin.h>

__attribute__((target("sse4.2")))
std::uint32_t crc32cHardwareUpdate(std::uint32_t crc, const unsigned char* data,
                                   std::size_t size) {
    std::uintptr_t address = reinterpret_cast<std::uintptr_t>(data);
    while (size > 0 && (address & 7U) != 0) {
        crc = static_cast<std::uint32_t>(_mm_crc32_u8(crc, *data));
        ++data;
        --size;
        ++address;
    }
    while (size >= sizeof(std::uint64_t)) {
        std::uint64_t word;
        std::memcpy(&word, data, sizeof(word));
        crc = static_cast<std::uint32_t>(_mm_crc32_u64(crc, word));
        data += sizeof(std::uint64_t);
        size -= sizeof(std::uint64_t);
    }
    while (size > 0) {
        crc = static_cast<std::uint32_t>(_mm_crc32_u8(crc, *data));
        ++data;
        --size;
    }
    return crc;
}

bool crc32cHardwareAvailable() {
    static const bool available = []() {
        __builtin_cpu_init();
        return __builtin_cpu_supports("sse4.2") != 0;
    }();
    return available;
}
#endif

[[noreturn]] void throwCorrupt(const std::string& message) {
    throw CorruptionError(message);
}

}  // namespace

std::uint32_t crc32Update(std::uint32_t crc, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
#if defined(__x86_64__) && defined(__GNUC__)
    if (crc32cHardwareAvailable()) {
        return crc32cHardwareUpdate(crc, bytes, size);
    }
#endif
    for (std::size_t i = 0; i < size; ++i) {
        crc = kCrcTable[(crc ^ bytes[i]) & 0xffU] ^ (crc >> 8);
    }
    return crc;
}

std::uint32_t crc32Finish(std::uint32_t crc) {
    return crc ^ 0xffffffffU;
}

void appendU8(std::string& output, std::uint8_t value) {
    output.push_back(static_cast<char>(value));
}

void appendU32(std::string& output, std::uint32_t value) {
    output.push_back(static_cast<char>(value & 0xffU));
    output.push_back(static_cast<char>((value >> 8) & 0xffU));
    output.push_back(static_cast<char>((value >> 16) & 0xffU));
    output.push_back(static_cast<char>((value >> 24) & 0xffU));
}

void appendU64(std::string& output, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        output.push_back(static_cast<char>((value >> shift) & 0xffULL));
    }
}

void appendString(std::string& output, std::string_view value) {
    if (value.size() > kMaxEncodedString) {
        throw GpiError("encoded string is too large");
    }
    appendU32(output, static_cast<std::uint32_t>(value.size()));
    output.append(value.data(), value.size());
}

void appendValue(std::string& output, const Value& value) {
    appendU8(output, static_cast<std::uint8_t>(value.type()));
    appendString(output, value.payload());
}

std::string encodeIndexKey(std::string_view key, const Value& value) {
    std::string result;
    result.reserve(4 + key.size() + 1 + 4 + value.payload().size());
    appendString(result, key);
    appendU8(result, static_cast<std::uint8_t>(value.type()));
    appendString(result, value.payload());
    return result;
}

std::uint8_t readU8(const char* data, std::size_t offset) {
    return static_cast<std::uint8_t>(data[offset]);
}

std::uint32_t readU32(const char* data, std::size_t offset) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(data + offset);
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint64_t readU64(const char* data, std::size_t offset) {
    std::uint64_t result = 0;
    for (int i = 0; i < 8; ++i) {
        result |= static_cast<std::uint64_t>(
                      static_cast<unsigned char>(data[offset + static_cast<std::size_t>(i)]))
                  << (8 * i);
    }
    return result;
}

std::uint8_t ByteReader::readU8() {
    if (remaining() < 1) {
        throwCorrupt("truncated encoded byte");
    }
    return static_cast<std::uint8_t>(data_[position_++]);
}

std::uint32_t ByteReader::readU32() {
    if (remaining() < 4) {
        throwCorrupt("truncated encoded u32");
    }
    std::uint32_t value = detail::readU32(data_.data(), position_);
    position_ += 4;
    return value;
}

std::uint64_t ByteReader::readU64() {
    if (remaining() < 8) {
        throwCorrupt("truncated encoded u64");
    }
    std::uint64_t value = detail::readU64(data_.data(), position_);
    position_ += 8;
    return value;
}

std::string ByteReader::readString() {
    const std::uint32_t length = readU32();
    if (length > kMaxEncodedString || remaining() < length) {
        throwCorrupt("invalid encoded string length");
    }
    std::string result(data_.substr(position_, length));
    position_ += length;
    return result;
}

Value ByteReader::readValue() {
    const auto type = static_cast<ValueType>(readU8());
    std::string payload = readString();
    switch (type) {
        case ValueType::Null:
            if (!payload.empty()) throwCorrupt("invalid null value");
            return Value();
        case ValueType::Bool:
            if (payload.size() != 1) throwCorrupt("invalid bool value");
            return Value::decode(type, std::move(payload));
        case ValueType::Int64:
            if (payload.size() != 8) throwCorrupt("invalid int64 value");
            return Value::decode(type, std::move(payload));
        case ValueType::Double:
            if (payload.size() != 8) throwCorrupt("invalid double value");
            return Value::decode(type, std::move(payload));
        case ValueType::String:
        case ValueType::Bytes:
            return Value::decode(type, std::move(payload));
        default:
            throwCorrupt("unknown property value type");
    }
}

}  // namespace gpi::detail
