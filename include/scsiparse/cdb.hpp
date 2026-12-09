#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "config.hpp"
#include "detail/byte_order.hpp"
#include "error.hpp"

namespace scsiparse {

// SCSI opcode group code is the top three bits (bits 7..5) of the opcode.
// SPC-4 length mapping:
//   group 0 ->  6 bytes        group 4 -> 16 bytes
//   group 1 -> 10 bytes        group 5 -> 12 bytes
//   group 3 -> variable (0x7F only, CDB total length held in byte 7)
//   groups 2, 6, 7 are reserved.

class CdbView {
public:
    constexpr CdbView() = default;

    [[nodiscard]] constexpr std::span<const std::byte> bytes() const noexcept {
        return frame_;
    }
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return frame_.size();
    }
    [[nodiscard]] constexpr std::uint8_t opcode() const noexcept {
        // Guard even against a default-constructed (failed-parse) view so a
        // caller mistake can never dereference an empty span.
        if (frame_.empty()) {
            return 0;
        }
        return detail::load_u8(frame_.data());
    }
    [[nodiscard]] constexpr unsigned group_code() const noexcept {
        return static_cast<unsigned>(opcode()) >> 5;
    }
    // Service action: the two-byte field at bytes 1..2 for a 0x7F CDB,
    // byte 1 for every fixed-length group.
    [[nodiscard]] constexpr std::uint16_t service_action() const noexcept {
        if (frame_.empty()) {
            return 0;
        }
        if (opcode() == 0x7F && frame_.size() >= 3) {
            return detail::load_be16(frame_.data() + 1);
        }
        return frame_.size() >= 2 ? detail::load_u8(frame_.data() + 1) : 0;
    }
    // Bounds-checked, UB-free byte accessor for callers walking fields.
    [[nodiscard]] constexpr std::optional<std::uint8_t>
    byte_at(std::size_t index) const noexcept {
        if (index >= frame_.size()) {
            return std::nullopt;
        }
        return detail::load_u8(frame_.data() + index);
    }

    [[nodiscard]] constexpr bool is_variable_length() const noexcept {
        return opcode() == 0x7F;
    }
    [[nodiscard]] constexpr std::optional<std::uint8_t>
    additional_cdb_length() const noexcept {
        if (opcode() != 0x7F || frame_.size() < 8) {
            return std::nullopt;
        }
        return detail::load_u8(frame_.data() + 7);
    }

private:
    friend constexpr std::pair<CdbView, ParseResult>
    parse_cdb(std::span<const std::byte>, CdbParseConfig) noexcept;

    explicit constexpr CdbView(std::span<const std::byte> frame) noexcept
        : frame_(frame) {}

    std::span<const std::byte> frame_;
};

[[nodiscard]] constexpr std::pair<CdbView, ParseResult>
parse_cdb(std::span<const std::byte> frame,
          CdbParseConfig config = {}) noexcept {
    if (frame.empty()) {
        return {CdbView{}, ParseResult{ParseError::empty_frame, 0}};
    }

    const std::uint8_t opcode = detail::load_u8(frame.data());
    const unsigned group = opcode >> 5;

    std::size_t cdb_length = 0;
    switch (group) {
    case 0: cdb_length = 6;  break;
    case 1: cdb_length = 10; break;
    case 4: cdb_length = 16; break;
    case 5: cdb_length = 12; break;
    case 3: {
        // Only the variable-length CDB opcode 0x7F is defined in group 3.
        if (opcode != 0x7F) {
            return {CdbView{}, ParseResult{ParseError::reserved_opcode, 0}};
        }
        if (frame.size() < 8) {
            return {CdbView{}, ParseResult{ParseError::truncated, frame.size()}};
        }
        const std::uint32_t additional = detail::load_u8(frame.data() + 7);
        if ((additional & 0x3u) != 0u) {
            return {CdbView{},
                    ParseResult{ParseError::bad_additional_alignment, 7}};
        }
        if (additional > config.max_additional_cdb_length) {
            return {CdbView{},
                    ParseResult{ParseError::additional_length_overflow, 7}};
        }
        // additional <= 252, so this add cannot overflow size_t.
        cdb_length = static_cast<std::size_t>(additional) + 8u;
        if (frame.size() < cdb_length) {
            return {CdbView{},
                    ParseResult{ParseError::truncated, frame.size()}};
        }
        break;
    }
    default: // groups 2, 6 and 7 have no standardized length mapping.
        return {CdbView{}, ParseResult{ParseError::bad_group_mapping, 0}};
    }

    if (frame.size() < cdb_length) {
        return {CdbView{},
                ParseResult{ParseError::truncated, frame.size()}};
    }
    if (config.exact_size && frame.size() != cdb_length) {
        return {CdbView{},
                ParseResult{ParseError::exact_size_mismatch, cdb_length}};
    }

    return {CdbView{frame.first(cdb_length)}, ParseResult{}};
}

[[nodiscard]] inline std::pair<CdbView, ParseResult>
parse_cdb(const void* data, std::size_t size,
          CdbParseConfig config = {}) noexcept {
    return parse_cdb(detail::as_bytes(data, size), config);
}

[[nodiscard]] inline std::pair<CdbView, ParseResult>
parse_cdb(std::span<const std::uint8_t> frame,
          CdbParseConfig config = {}) noexcept {
    return parse_cdb(detail::as_bytes(frame), config);
}

} // namespace scsiparse
