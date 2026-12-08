#pragma once

#include "sqlite_recovery/diagnostic.hpp"
#include "sqlite_recovery/varint.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace sqlite_recovery {

inline constexpr std::uint32_t kDefaultMaxSerialFields = 32768;

struct SourceLocation {
    std::uint64_t file_offset = 0;
    std::uint32_t page = 0;
    std::uint32_t page_offset = 0;
    std::uint32_t cell_index = kNoCell;
    std::uint32_t depth = 0;
};

struct DecodeOptions {
    std::uint32_t max_fields = kDefaultMaxSerialFields;
};

enum class SerialKind : std::uint8_t {
    null,
    integer,
    real,
    text,
    blob,
};

using SerialValue = std::variant<std::monostate, std::int64_t, double, std::string, std::vector<std::uint8_t>>;

// Preserves the exact on-disk serial type in addition to the decoded value.
struct SerialField {
    std::uint64_t serial_type = 0;
    SerialKind kind = SerialKind::null;
    std::uint64_t byte_size = 0;
    std::uint64_t payload_offset = 0;
    SerialValue value;

    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::monostate>(value); }
};

struct Record {
    std::uint64_t header_size = 0;
    std::vector<SerialField> fields;
};

[[nodiscard]] Result<Record> decode_record(std::span<const std::uint8_t> payload,
                                           const DecodeOptions& options = {},
                                           SourceLocation location = {});

} // namespace sqlite_recovery
