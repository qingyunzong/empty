#pragma once

#include <cstddef>
#include <string_view>

namespace scsiparse {

// All failure modes produced by the read-only validators. The enum is
// intentionally exhaustive so callers can map every value to a policy action.
enum class ParseError : unsigned char {
    ok = 0,
    empty_frame,                  // zero-length input
    truncated,                    // declared structure extends past the frame
    bad_group_mapping,            // opcode group code 2, 6 or 7 (reserved)
    reserved_opcode,              // group 3 opcode other than 0x7F
    bad_additional_alignment,     // 0x7F Additional CDB Length not % 4
    additional_length_overflow,   // declared length exceeds buffer/policy cap
    exact_size_mismatch,          // frame larger than the declared CDB
    unsupported_response_code,    // sense response code is not 0x70..0x73/F0/F1
    not_descriptor_format,        // walker called on a fixed-format sense frame
    descriptor_truncated,         // a descriptor header/payload is incomplete
    descriptor_length_mismatch,   // descriptor chain does not close the region
    recursion_exceeded,           // nested descriptor depth exceeds policy cap
    out_of_range,                 // accessor index outside the validated view
};

struct ParseResult {
    ParseError error = ParseError::ok;
    // Byte offset within the input frame where the violation was detected.
    std::size_t offset = 0;

    [[nodiscard]] constexpr bool ok() const noexcept {
        return error == ParseError::ok;
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return ok();
    }
};

[[nodiscard]] constexpr std::string_view error_message(ParseError e) noexcept {
    switch (e) {
    case ParseError::ok:                         return "ok";
    case ParseError::empty_frame:                return "empty frame";
    case ParseError::truncated:                  return "declared structure is truncated";
    case ParseError::bad_group_mapping:          return "reserved SCSI opcode group code";
    case ParseError::reserved_opcode:            return "reserved opcode within variable-length group";
    case ParseError::bad_additional_alignment:   return "Additional CDB Length is not four-byte aligned";
    case ParseError::additional_length_overflow: return "declared additional length overflows buffer or policy";
    case ParseError::exact_size_mismatch:        return "frame size does not match declared CDB length";
    case ParseError::unsupported_response_code:  return "unsupported sense response code";
    case ParseError::not_descriptor_format:      return "sense frame is not descriptor format";
    case ParseError::descriptor_truncated:       return "sense descriptor is truncated";
    case ParseError::descriptor_length_mismatch: return "sense descriptor region is not exactly closed";
    case ParseError::recursion_exceeded:         return "nested descriptor depth exceeds policy cap";
    case ParseError::out_of_range:               return "accessor index is out of range";
    }
    return "unknown parse error";
}

} // namespace scsiparse
