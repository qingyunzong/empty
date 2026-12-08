#include "sqlite_recovery/record.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <string>
#include <utility>

namespace sqlite_recovery {

namespace {

struct SerialTypeInfo {
    SerialKind kind = SerialKind::null;
    std::uint64_t byte_size = 0;
    bool valid = true;
};

SerialTypeInfo serial_type_info(std::uint64_t serial_type) {
    switch (serial_type) {
    case 0: return {SerialKind::null, 0, true};
    case 1: return {SerialKind::integer, 1, true};
    case 2: return {SerialKind::integer, 2, true};
    case 3: return {SerialKind::integer, 3, true};
    case 4: return {SerialKind::integer, 4, true};
    case 5: return {SerialKind::integer, 6, true};
    case 6: return {SerialKind::integer, 8, true};
    case 7: return {SerialKind::real, 8, true};
    case 8: return {SerialKind::integer, 0, true};
    case 9: return {SerialKind::integer, 0, true};
    case 10:
    case 11:
        return {SerialKind::null, 0, false};
    default:
        break;
    }

    const std::uint64_t length = (serial_type - 12u) / 2u;
    const bool text = ((serial_type - 12u) & 1u) != 0u;
    return {text ? SerialKind::text : SerialKind::blob, length, true};
}

Diagnostic located(SourceLocation location,
                   ErrorCode code,
                   std::uint64_t record_offset,
                   std::string detail) {
    Diagnostic diagnostic;
    diagnostic.code = code;
    diagnostic.file_offset = location.file_offset;
    diagnostic.page = location.page;
    diagnostic.page_offset = location.page_offset;
    diagnostic.cell_index = location.cell_index;
    diagnostic.depth = location.depth;
    diagnostic.related = record_offset;
    diagnostic.detail = std::move(detail);
    return diagnostic;
}

std::int64_t decode_signed_integer(std::span<const std::uint8_t> bytes) {
    std::uint64_t value = 0;
    for (const std::uint8_t byte : bytes) {
        value = (value << 8u) | byte;
    }

    if (bytes.size() < 8u && !bytes.empty()) {
        const std::uint64_t sign_bit = std::uint64_t{1}
            << (static_cast<unsigned>(bytes.size()) * 8u - 1u);
        if ((value & sign_bit) != 0u) {
            const unsigned shift = static_cast<unsigned>(bytes.size() * 8u);
            value |= ~std::uint64_t{0} << shift;
        }
    }
    return std::bit_cast<std::int64_t>(value);
}

double decode_real(std::span<const std::uint8_t> bytes) {
    std::uint64_t bits = 0;
    for (const std::uint8_t byte : bytes) {
        bits = (bits << 8u) | byte;
    }
    return std::bit_cast<double>(bits);
}

} // namespace

Result<Record> decode_record(std::span<const std::uint8_t> payload,
                             const DecodeOptions& options,
                             SourceLocation location) {
    if (payload.empty()) {
        return located(location, ErrorCode::invalid_record_header, 0,
                       "record payload is empty");
    }
    if (options.max_fields > 0xffffffffu) {
        return located(location, ErrorCode::invalid_argument, 0,
                       "max_fields does not fit in 32 bits");
    }

    const auto header_varint = read_varint_bounded(
        payload, 0, static_cast<std::uint64_t>(payload.size()), Diagnostic{});
    if (!header_varint) {
        Diagnostic diagnostic = located(location, header_varint.diagnostic().code,
                                        header_varint.diagnostic().page_offset,
                                        header_varint.diagnostic().detail);
        return diagnostic;
    }

    const std::uint64_t header_size = header_varint.value().varint.value;
    const std::uint32_t serial_begin = header_varint.value().next_offset;
    if (header_size < serial_begin) {
        return located(location, ErrorCode::invalid_record_header, 0,
                       "record header size is smaller than its own varint");
    }
    if (header_size > payload.size()) {
        return located(location, ErrorCode::record_header_overflow, 0,
                       "record header size " + std::to_string(header_size) +
                           " exceeds payload size " + std::to_string(payload.size()));
    }

    const std::uint32_t header_end = static_cast<std::uint32_t>(header_size);
    std::uint32_t cursor = serial_begin;
    std::uint64_t data_offset = header_size;
    Record record;
    record.header_size = header_size;

    while (cursor < header_end) {
        if (record.fields.size() >= options.max_fields) {
            return located(location, ErrorCode::record_too_many_fields, cursor,
                           "record has more than " + std::to_string(options.max_fields) +
                               " serial types");
        }

        const std::span<const std::uint8_t> header_bytes = payload.first(header_end);
        auto serial_varint = read_varint(header_bytes, cursor, Diagnostic{});
        if (!serial_varint) {
            return located(location, ErrorCode::record_header_overflow, cursor,
                           "serial type varint crosses the record header boundary");
        }
        if (serial_varint.value().next_offset > header_end) {
            return located(location, ErrorCode::record_header_overflow, cursor,
                           "serial type varint crosses the record header boundary");
        }

        const std::uint64_t serial_type = serial_varint.value().varint.value;
        const SerialTypeInfo type_info = serial_type_info(serial_type);
        if (!type_info.valid) {
            return located(location, ErrorCode::invalid_serial_type, cursor,
                           "reserved serial type " + std::to_string(serial_type));
        }

        const std::uint64_t remaining = payload.size() >= data_offset
                                            ? payload.size() - data_offset
                                            : 0u;
        if (data_offset > payload.size() || type_info.byte_size > remaining) {
            return located(location, ErrorCode::record_field_overflow,
                           serial_varint.value().next_offset,
                           "serial type " + std::to_string(serial_type) + " needs " +
                               std::to_string(type_info.byte_size) +
                               " payload bytes but only " + std::to_string(remaining) +
                               " remain");
        }

        SerialField field;
        field.serial_type = serial_type;
        field.kind = type_info.kind;
        field.byte_size = type_info.byte_size;
        field.payload_offset = data_offset;

        const std::span<const std::uint8_t> field_bytes =
            payload.subspan(static_cast<std::size_t>(data_offset),
                            static_cast<std::size_t>(type_info.byte_size));

        switch (type_info.kind) {
        case SerialKind::null:
            field.value = std::monostate{};
            break;
        case SerialKind::integer:
            if (serial_type == 8u) {
                field.value = std::int64_t{0};
            } else if (serial_type == 9u) {
                field.value = std::int64_t{1};
            } else {
                field.value = decode_signed_integer(field_bytes);
            }
            break;
        case SerialKind::real:
            field.value = decode_real(field_bytes);
            break;
        case SerialKind::text:
            field.value = std::string(reinterpret_cast<const char*>(field_bytes.data()),
                                      field_bytes.size());
            break;
        case SerialKind::blob:
            field.value = std::vector<std::uint8_t>(field_bytes.begin(), field_bytes.end());
            break;
        }

        record.fields.push_back(std::move(field));
        data_offset += type_info.byte_size;
        cursor = serial_varint.value().next_offset;
    }

    if (cursor != header_end) {
        return located(location, ErrorCode::record_header_mismatch, cursor,
                       "serial type list ends at " + std::to_string(cursor) +
                           " but record header ends at " + std::to_string(header_end));
    }
    if (data_offset != payload.size()) {
        return located(location, ErrorCode::record_payload_mismatch,
                       static_cast<std::uint32_t>(std::min<std::uint64_t>(
                           data_offset, std::numeric_limits<std::uint32_t>::max())),
                       "serial types consume " + std::to_string(data_offset) +
                           " bytes but payload contains " +
                           std::to_string(payload.size()));
    }

    return record;
}

} // namespace sqlite_recovery
