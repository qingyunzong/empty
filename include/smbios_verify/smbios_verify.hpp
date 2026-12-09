#pragma once

// Embeddable, read-only SMBIOS 2.x / 3.x entry-point and structure-table
// verification library.
//
// Guarantees:
//   * C++20, header-only, no heap allocation, no exceptions, no globals.
//   * Every memory access is bounds-checked against the caller-provided
//     buffer; the parser never dereferences SMBIOS physical addresses.
//   * No undefined behavior on arbitrary (possibly hostile) input.
//   * Reentrant and safe to invoke concurrently on distinct or identical
//     read-only buffers.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>

namespace smbios_verify {

inline constexpr std::size_t npos = static_cast<std::size_t>(-1);

// SMBIOS fixed geometry.
inline constexpr std::size_t entry_2x_size = 0x1F;       // "_SM_" entry point
inline constexpr std::size_t entry_3x_size = 0x18;       // "_SM3_" entry point
inline constexpr std::size_t min_structure_header = 4;   // type, length, handle(2)
inline constexpr std::uint8_t end_of_table_type = 127;   // Type 127

enum class ErrorCode : std::uint8_t {
    Ok = 0,
    EmptyBuffer,
    Truncated,
    BadAnchor,
    BadChecksum,
    BadLength,
    BadVersion,
    TableLengthMismatch,
    StructureTooSmall,
    StructureLengthOutOfBounds,
    MissingDoubleNul,
    Type127Missing,
    Type127NotFinal,
    TrailingBytes,
    StructureCountMismatch,
    MaxStructureSizeExceeded,
};

[[nodiscard]] inline const char* error_message(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok:                         return "ok";
        case ErrorCode::EmptyBuffer:                return "empty or null buffer";
        case ErrorCode::Truncated:                  return "buffer ends before a fixed-size region is complete";
        case ErrorCode::BadAnchor:                  return "invalid SMBIOS anchor string";
        case ErrorCode::BadChecksum:                return "entry-point byte-sum checksum mismatch";
        case ErrorCode::BadLength:                  return "declared entry-point or structure length is invalid";
        case ErrorCode::BadVersion:                 return "SMBIOS version does not match the entry-point family";
        case ErrorCode::TableLengthMismatch:        return "declared structure-table length does not match parsed length";
        case ErrorCode::StructureTooSmall:          return "structure formatted length is below the 4-byte minimum header";
        case ErrorCode::StructureLengthOutOfBounds: return "structure formatted length runs past the end of the table";
        case ErrorCode::MissingDoubleNul:           return "string area is not terminated by a double-NUL marker";
        case ErrorCode::Type127Missing:             return "table ends without an End-of-Table (Type 127) structure";
        case ErrorCode::Type127NotFinal:            return "a forged structure follows the Type 127 end marker";
        case ErrorCode::TrailingBytes:              return "non-table bytes follow the Type 127 structure";
        case ErrorCode::StructureCountMismatch:     return "declared SMBIOS structure count does not match parsed count";
        case ErrorCode::MaxStructureSizeExceeded:   return "structure exceeds the declared maximum structure size";
    }
    return "unknown error";
}

struct VerifyOptions {
    // When true, any byte after the Type 127 terminator is an error.
    // When false (default), all-zero padding is accepted; non-zero trailing
    // bytes are still rejected.
    bool strict_trailing = false;

    // SMBIOS 2.x entry points declare a 16-bit structure count. When enabled,
    // the combined verifiers require the parsed count (including Type 127) to
    // match. When expected_structure_count is zero, the entry-point value is
    // used automatically.
    bool enforce_structure_count = false;
    std::uint32_t expected_structure_count = 0;

    // SMBIOS 2.x entry points declare the maximum supported structure size.
    // When enabled, every parsed structure (formatted area + string area +
    // terminator) must fit. When max_structure_size is zero, the entry-point
    // value is used automatically.
    bool enforce_max_structure_size = false;
    std::uint32_t max_structure_size = 0;
};

struct EntryInfo {
    enum class Kind : std::uint8_t { Unknown, Smbios2x, Smbios3x };

    Kind kind = Kind::Unknown;
    std::uint8_t major = 0;
    std::uint8_t minor = 0;
    std::uint8_t dmi_revision = 0;        // 2.x only, offset 0x14
    std::uint8_t entry_length = 0;        // declared EP length (0x1F / 0x18)
    std::uint16_t max_structure_size = 0; // 2.x only, offset 0x08
    std::uint16_t structure_count = 0;    // 2.x only, offset 0x1C
    std::uint32_t table_address32 = 0;    // 2.x offset 0x18
    std::uint64_t table_address64 = 0;    // 3.x offset 0x10 (zero-extended on 2.x)
    std::uint32_t table_size = 0;         // 2.x offset 0x16 (16-bit), 3.x offset 0x0C
};

struct VerifyReport {
    ErrorCode error = ErrorCode::Ok;
    std::size_t offset = 0;               // failure offset within the supplied buffer
    std::size_t structures = 0;           // fully parsed structures, including Type 127
    std::size_t bytes_consumed = 0;       // bytes walked up to and including Type 127
    bool has_entry = false;
    EntryInfo entry{};

    [[nodiscard]] bool ok() const noexcept { return error == ErrorCode::Ok; }
    explicit operator bool() const noexcept { return ok(); }
};

// Bounded view of one SMBIOS structure. All pointers alias the caller's
// buffer and are valid only while that buffer remains alive and unchanged.
struct StructureView {
    std::size_t index = 0;                // zero-based ordinal in the table
    std::uint8_t type = 0;
    std::uint8_t length = 0;              // formatted-area length
    std::uint16_t handle = 0;
    const std::uint8_t* formatted = nullptr; // `length` bytes
    const std::uint8_t* strings = nullptr;   // raw string area, strings_size bytes
    std::size_t strings_size = 0;
    std::size_t total_size = 0;           // formatted area + strings + double NUL

    // Number of 1-based string indices available. This equals the number of
    // NUL terminators: each non-empty string contributes one, and an empty
    // string set (strings_size == 0) reports zero.
    [[nodiscard]] std::size_t string_count() const noexcept {
        std::size_t count = 0;
        for (std::size_t i = 0; i < strings_size; ++i) {
            if (strings[i] == 0U) {
                ++count;
            }
        }
        if (strings_size != 0) {
            ++count; // terminating NUL that closes the final string
        }
        return count;
    }

    // SMBIOS string references are 1-based. Index 0 and out-of-range indices
    // yield an empty view.
    [[nodiscard]] std::string_view string_by_index(std::size_t one_based) const noexcept {
        if (one_based == 0U || strings == nullptr) {
            return {};
        }
        std::size_t ordinal = 1;
        std::size_t start = 0;
        for (std::size_t i = 0; i < strings_size; ++i) {
            if (strings[i] == 0U) {
                if (ordinal == one_based) {
                    return {reinterpret_cast<const char*>(strings + start), i - start};
                }
                ++ordinal;
                start = i + 1;
            }
        }
        if (ordinal == one_based && start < strings_size) {
            return {reinterpret_cast<const char*>(strings + start),
                    strings_size - start};
        }
        return {};
    }
};

namespace detail {

[[nodiscard]] inline std::uint16_t load_le16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(p[0]) |
        (static_cast<std::uint16_t>(p[1]) << 8));
}

[[nodiscard]] inline std::uint32_t load_le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

[[nodiscard]] inline std::uint64_t load_le64(const std::uint8_t* p) noexcept {
    std::uint8_t bytes[8];
    std::memcpy(bytes, p, sizeof(bytes));
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(bytes[i]) << (8U * i);
    }
    return value;
}

struct NullSink {
    void on_structure(const StructureView&) const noexcept {}
};

} // namespace detail

// 8-bit modular checksum: the byte sum over [data, data+size) must be 0 mod 256.
[[nodiscard]] inline bool checksum8_valid(const std::uint8_t* data,
                                          std::size_t size) noexcept {
    if (data == nullptr) {
        return false;
    }
    unsigned int sum = 0;
    for (std::size_t i = 0; i < size; ++i) {
        sum += data[i];
    }
    return (sum & 0xFFU) == 0U;
}

// Locate the first adjacent pair of NUL bytes. Returns the offset of the
// first NUL, or npos when the marker is absent. Bounded to [data, data+size);
// no read ever escapes that range. Uses 64-bit SWAR zero detection with a
// scalar tail and is endian-neutral.
[[nodiscard]] inline std::size_t find_double_nul(const std::uint8_t* data,
                                                 std::size_t size) noexcept {
    if (data == nullptr || size < 2) {
        return npos;
    }

    constexpr std::uint64_t ones = 0x0101010101010101ULL;
    constexpr std::uint64_t highs = 0x8080808080808080ULL;

    std::size_t i = 0;
    bool previous_zero = false;
    for (; i + 8 <= size; i += 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, data + i, sizeof(word));
        const std::uint64_t zero_lanes = (word - ones) & ~word & highs;

        if (zero_lanes != 0U || previous_zero) {
            for (std::size_t lane = 0; lane < 8; ++lane) {
                if (data[i + lane] == 0U) {
                    if (lane == 0 && previous_zero) {
                        return i - 1;
                    }
                    if (lane + 1 < 8 && data[i + lane + 1] == 0U) {
                        return i + lane;
                    }
                }
            }
        }
        previous_zero = (data[i + 7] == 0U);
    }

    if (previous_zero && i < size && data[i] == 0U) {
        return i - 1;
    }

    for (; i < size; ++i) {
        if (data[i] == 0U) {
            if (i + 1 < size && data[i + 1] == 0U) {
                return i;
            }
        }
    }
    return npos;
}

namespace detail {

template <class Sink>
VerifyReport parse_table_core(const std::uint8_t* table, std::size_t size,
                              const VerifyOptions& options, Sink& sink)
    noexcept(noexcept(sink.on_structure(std::declval<const StructureView&>()))) {
    VerifyReport report;
    if (table == nullptr || size == 0) {
        report.error = ErrorCode::EmptyBuffer;
        return report;
    }

    std::size_t pos = 0;
    while (pos < size) {
        // Every structure starts with a 4-byte fixed header.
        if (size - pos < min_structure_header) {
            report.error = ErrorCode::Truncated;
            report.offset = pos;
            return report;
        }

        const std::uint8_t type = table[pos];
        const std::uint8_t formatted_length = table[pos + 1];

        if (formatted_length < min_structure_header) {
            report.error = ErrorCode::StructureTooSmall;
            report.offset = pos;
            return report;
        }
        if (static_cast<std::size_t>(formatted_length) > size - pos) {
            report.error = ErrorCode::StructureLengthOutOfBounds;
            report.offset = pos;
            return report;
        }

        const std::size_t strings_begin = pos + formatted_length;
        const std::size_t relative =
            find_double_nul(table + strings_begin, size - strings_begin);
        if (relative == npos) {
            report.error = ErrorCode::MissingDoubleNul;
            report.offset = strings_begin;
            return report;
        }

        // `relative` points at the first NUL of the terminating pair; the
        // string area itself ends immediately before that marker.
        const std::size_t strings_end = strings_begin + relative;
        const std::size_t structure_end = strings_end + 2;
        const std::size_t total_size = structure_end - pos;

        if (options.enforce_max_structure_size &&
            options.max_structure_size != 0 &&
            total_size > options.max_structure_size) {
            report.error = ErrorCode::MaxStructureSizeExceeded;
            report.offset = pos;
            return report;
        }

        StructureView view;
        view.index = report.structures;
        view.type = type;
        view.length = formatted_length;
        view.handle = load_le16(table + pos + 2);
        view.formatted = table + pos;
        view.strings = table + strings_begin;
        view.strings_size = relative;
        view.total_size = total_size;
        sink.on_structure(view);

        ++report.structures;
        report.bytes_consumed = structure_end;

        if (type == end_of_table_type) {
            if (structure_end == size) {
                return report; // Ok: exact closure.
            }
            if (options.strict_trailing) {
                report.error = ErrorCode::TrailingBytes;
                report.offset = structure_end;
                return report;
            }
            for (std::size_t k = structure_end; k < size; ++k) {
                if (table[k] != 0U) {
                    const std::size_t remaining = size - structure_end;
                    const std::uint8_t forged_length =
                        remaining > 1 ? table[structure_end + 1] : 0;
                    if (remaining >= min_structure_header &&
                        forged_length >= min_structure_header &&
                        static_cast<std::size_t>(forged_length) <= remaining) {
                        report.error = ErrorCode::Type127NotFinal;
                    } else {
                        report.error = ErrorCode::TrailingBytes;
                    }
                    report.offset = structure_end;
                    return report;
                }
            }
            return report; // Ok: all-zero padding.
        }

        pos = structure_end;
    }

    report.error = ErrorCode::Type127Missing;
    report.offset = size;
    return report;
}

} // namespace detail

// Verify a structure table in isolation (no entry point). The table must
// contain at least one structure, every string area must end in double NUL,
// and a Type 127 structure must close the table without forged successors.
[[nodiscard]] inline VerifyReport verify_table(const std::uint8_t* table,
                                               std::size_t size,
                                               const VerifyOptions& options = {}) noexcept {
    detail::NullSink sink;
    return detail::parse_table_core(table, size, options, sink);
}

[[nodiscard]] inline VerifyReport verify_table(std::span<const std::uint8_t> table,
                                               const VerifyOptions& options = {}) noexcept {
    return verify_table(table.data(), table.size(), options);
}

// Verify a table and invoke `visitor` for every successfully parsed
// structure. The visitor receives a StructureView aliasing the input buffer
// and must not throw.
template <class Visitor>
[[nodiscard]] VerifyReport walk_structures(const std::uint8_t* table, std::size_t size,
                                           Visitor&& visitor,
                                           const VerifyOptions& options = {})
    noexcept(noexcept(visitor(std::declval<const StructureView&>()))) {
    struct Adapter {
        Visitor* target;
        void on_structure(const StructureView& view)
            noexcept(noexcept((*target)(view))) {
            (*target)(view);
        }
    } adapter{&visitor};
    return detail::parse_table_core(table, size, options, adapter);
}

template <class Visitor>
[[nodiscard]] VerifyReport walk_structures(std::span<const std::uint8_t> table,
                                           Visitor&& visitor,
                                           const VerifyOptions& options = {})
    noexcept(noexcept(visitor(std::declval<const StructureView&>()))) {
    return walk_structures(table.data(), table.size(),
                           std::forward<Visitor>(visitor), options);
}

namespace detail {

[[nodiscard]] inline bool anchor_is(const std::uint8_t* p, char a, char b,
                                    char c, char d) noexcept {
    return p[0] == static_cast<std::uint8_t>(a) &&
           p[1] == static_cast<std::uint8_t>(b) &&
           p[2] == static_cast<std::uint8_t>(c) &&
           p[3] == static_cast<std::uint8_t>(d);
}

[[nodiscard]] inline bool anchor_is5(const std::uint8_t* p, char a, char b,
                                     char c, char d, char e) noexcept {
    return anchor_is(p, a, b, c, d) && p[4] == static_cast<std::uint8_t>(e);
}

} // namespace detail

// Verify an SMBIOS entry point ("_SM_" 2.x or "_SM3_" 3.x): anchor strings,
// declared length, version family and byte-sum checksums (including the
// embedded "_DMI_" intermediate checksum for 2.x). Physical table addresses
// are recorded for inspection but never dereferenced.
[[nodiscard]] inline VerifyReport verify_entry(const std::uint8_t* entry,
                                               std::size_t size) noexcept {
    VerifyReport report;
    if (entry == nullptr || size == 0) {
        report.error = ErrorCode::EmptyBuffer;
        return report;
    }

    if (size < 4) {
        report.error = ErrorCode::Truncated;
        report.offset = size;
        return report;
    }

    const bool is_2x = detail::anchor_is(entry, '_', 'S', 'M', '_');
    const bool is_3x = detail::anchor_is5(entry, '_', 'S', 'M', '3', '_');
    if (!is_2x && !is_3x) {
        report.error = ErrorCode::BadAnchor;
        report.offset = 0;
        return report;
    }

    const std::size_t fixed_size = is_2x ? entry_2x_size : entry_3x_size;
    if (size < fixed_size) {
        report.error = ErrorCode::Truncated;
        report.offset = size;
        return report;
    }

    const std::uint8_t declared_length = entry[is_2x ? 0x05 : 0x06];
    if (declared_length < fixed_size || static_cast<std::size_t>(declared_length) > size) {
        report.error = ErrorCode::BadLength;
        report.offset = is_2x ? 0x05 : 0x06;
        return report;
    }

    if (!checksum8_valid(entry, declared_length)) {
        report.error = ErrorCode::BadChecksum;
        report.offset = is_2x ? 0x04 : 0x05;
        return report;
    }

    EntryInfo info;
    info.entry_length = declared_length;

    if (is_2x) {
        info.kind = EntryInfo::Kind::Smbios2x;
        info.major = entry[0x06];
        info.minor = entry[0x07];
        info.max_structure_size = detail::load_le16(entry + 0x08);
        if (!detail::anchor_is5(entry + 0x0F, '_', 'D', 'M', 'I', '_')) {
            report.error = ErrorCode::BadAnchor;
            report.offset = 0x0F;
            return report;
        }
        info.dmi_revision = entry[0x14];
        info.table_size = detail::load_le16(entry + 0x16);
        info.table_address32 = detail::load_le32(entry + 0x18);
        info.table_address64 = info.table_address32;
        info.structure_count = detail::load_le16(entry + 0x1C);
        if (!checksum8_valid(entry + 0x0F, 0x0F)) {
            report.error = ErrorCode::BadChecksum;
            report.offset = 0x15;
            return report;
        }
        if (info.major != 2) {
            report.error = ErrorCode::BadVersion;
            report.offset = 0x06;
            return report;
        }
    } else {
        info.kind = EntryInfo::Kind::Smbios3x;
        info.major = entry[0x07];
        info.minor = entry[0x08];
        info.table_size = detail::load_le32(entry + 0x0C);
        info.table_address64 = detail::load_le64(entry + 0x10);
        if (info.major != 3) {
            report.error = ErrorCode::BadVersion;
            report.offset = 0x07;
            return report;
        }
    }

    report.has_entry = true;
    report.entry = info;
    return report;
}

[[nodiscard]] inline VerifyReport verify_entry(std::span<const std::uint8_t> entry) noexcept {
    return verify_entry(entry.data(), entry.size());
}

namespace detail {

inline void apply_entry_options(VerifyOptions& options, const EntryInfo& info) noexcept {
    if (info.kind == EntryInfo::Kind::Smbios2x) {
        if (options.expected_structure_count == 0) {
            options.expected_structure_count = info.structure_count;
        }
        if (options.max_structure_size == 0) {
            options.max_structure_size = info.max_structure_size;
        }
    }
}

} // namespace detail

// Verify a validated entry point together with its separately supplied
// structure table. Enforces declared table length closure and, when enabled,
// the 2.x structure count / maximum structure size fields.
[[nodiscard]] inline VerifyReport verify_entry_and_table(
    const VerifyReport& entry_report,
    const std::uint8_t* table, std::size_t table_size,
    VerifyOptions options = {}) noexcept {
    if (!entry_report.ok() || !entry_report.has_entry) {
        return entry_report;
    }

    const EntryInfo& info = entry_report.entry;
    if (table == nullptr || table_size == 0) {
        VerifyReport report = entry_report;
        report.error = ErrorCode::EmptyBuffer;
        return report;
    }
    if (info.table_size != table_size) {
        VerifyReport report = entry_report;
        report.error = ErrorCode::TableLengthMismatch;
        report.offset = 0;
        return report;
    }

    detail::apply_entry_options(options, info);
    VerifyReport report = verify_table(table, table_size, options);
    if (!report.ok()) {
        return report;
    }
    report.has_entry = true;
    report.entry = info;

    if (options.enforce_structure_count &&
        static_cast<std::uint32_t>(report.structures) !=
            options.expected_structure_count) {
        report.error = ErrorCode::StructureCountMismatch;
        report.offset = 0;
        return report;
    }
    return report;
}

[[nodiscard]] inline VerifyReport verify_entry_and_table(
    const VerifyReport& entry_report,
    std::span<const std::uint8_t> table,
    VerifyOptions options = {}) noexcept {
    return verify_entry_and_table(entry_report, table.data(), table.size(), options);
}

// One-shot verifier for a contiguous image holding the entry point followed
// (with no padding) by the structure table, e.g. a captured SMBIOS dump.
[[nodiscard]] inline VerifyReport verify_contiguous_image(
    const std::uint8_t* image, std::size_t image_size,
    VerifyOptions options = {}) noexcept {
    VerifyReport entry_report = verify_entry(image, image_size);
    if (!entry_report.ok()) {
        return entry_report;
    }

    const std::size_t header = entry_report.entry.entry_length;
    if (header > image_size ||
        static_cast<std::size_t>(entry_report.entry.table_size) >
            image_size - header) {
        entry_report.error = ErrorCode::TableLengthMismatch;
        entry_report.offset = header;
        return entry_report;
    }
    return verify_entry_and_table(entry_report, image + header,
                                  entry_report.entry.table_size, options);
}

[[nodiscard]] inline VerifyReport verify_contiguous_image(
    std::span<const std::uint8_t> image,
    VerifyOptions options = {}) noexcept {
    return verify_contiguous_image(image.data(), image.size(), options);
}

} // namespace smbios_verify
