#pragma once

#include <cstdint>

namespace scsiparse {

// Validators never allocate and never modify input. These structures only
// carry policy choices, so they are safe to construct per parse call even
// under concurrent access.

struct CdbParseConfig {
    // When true, a frame whose trailing bytes exceed the opcode-declared CDB
    // length fails with exact_size_mismatch. When false, only the declared
    // prefix is validated and exposed.
    bool exact_size = false;
    // Maximum Additional CDB Length accepted for a 0x7F variable CDB.
    // 252 is the SPC-4 architectural cap (8 + 252 = 260 total bytes).
    std::uint8_t max_additional_cdb_length = 252;
};

struct SenseParseConfig {
    // When true, any additional-length declaration that extends past the
    // supplied frame is reported as truncated. When false, the validated
    // region is clamped to the frame and parsing succeeds on the available
    // bytes (the descriptor chain must still close inside that region).
    bool strict_truncation = true;
    // Architectural cap for fixed-format sense data (SPC-4): ADDITIONAL
    // SENSE CODE LENGTH may not exceed 244, i.e. 252 total bytes.
    std::uint8_t max_fixed_additional_length = 244;
    // Maximum nesting depth for container sense descriptors. Top-level
    // descriptors live at depth 0. A small cap bounds stack usage even
    // against a maliciously self-referential descriptor.
    std::uint8_t max_descriptor_depth = 8;
};

} // namespace scsiparse
