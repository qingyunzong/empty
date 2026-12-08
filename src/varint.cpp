#include "sqlite_recovery/varint.hpp"

#include <algorithm>
#include <string>

namespace sqlite_recovery {

namespace {

Diagnostic with_code(Diagnostic location, ErrorCode code, std::uint32_t offset, std::string detail) {
    location.code = code;
    location.page_offset = offset;
    location.detail = std::move(detail);
    return location;
}

} // namespace

Result<DecodedVarint> read_varint(std::span<const std::uint8_t> data,
                                  std::uint32_t offset,
                                  Diagnostic location) {
    if (offset >= data.size()) {
        return with_code(std::move(location), ErrorCode::varint_truncated, offset,
                         "varint starts beyond the available bytes");
    }

    std::uint64_t value = 0;
    const std::uint32_t limit = static_cast<std::uint32_t>(
        std::min<std::size_t>(data.size(), static_cast<std::size_t>(offset) + 9u));

    for (std::uint32_t cursor = offset; cursor < limit; ++cursor) {
        const std::uint8_t byte = data[cursor];
        const std::uint8_t byte_index = static_cast<std::uint8_t>(cursor - offset);

        if (byte_index == 8u) {
            value = (value << 8u) | byte;
            return DecodedVarint{Varint{value, 9}, cursor + 1u};
        }

        value = (value << 7u) | (byte & 0x7fu);
        if ((byte & 0x80u) == 0) {
            return DecodedVarint{Varint{value, static_cast<std::uint8_t>(byte_index + 1u)},
                                 cursor + 1u};
        }
    }

    return with_code(std::move(location), ErrorCode::varint_truncated, limit,
                     "unterminated Huffman varint (nine-byte limit reached)");
}

Result<DecodedVarint> read_varint_bounded(std::span<const std::uint8_t> data,
                                          std::uint32_t offset,
                                          std::uint64_t max_value,
                                          Diagnostic location) {
    auto decoded = read_varint(data, offset, location);
    if (!decoded) {
        return decoded.diagnostic();
    }
    if (decoded.value().varint.value > max_value) {
        Diagnostic diagnostic = location;
        diagnostic.code = ErrorCode::varint_overflow;
        diagnostic.page_offset = offset;
        diagnostic.related = decoded.value().varint.value;
        diagnostic.detail =
            (decoded.value().varint.bytes == 9u ? "nine-byte varint value " : "varint value ") +
            std::to_string(decoded.value().varint.value) + " exceeds limit " +
            std::to_string(max_value);
        return diagnostic;
    }
    return decoded.value();
}

} // namespace sqlite_recovery
