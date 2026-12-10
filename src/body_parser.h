// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "tacacspp/tacacspp.h"

namespace tacacspp::detail {

struct ParseResult {
  BodyKind kind = BodyKind::Unknown;
  std::uint8_t fixed[5] = {};
  Field variable[5] = {};
  std::vector<Field> args;
};

// Parse a full (already deobfuscated, when applicable) body of a packet of
// the given type and sequence parity. Every span in the result references
// `body`; nothing is copied. Returns Error::LengthMismatch when the declared
// sub-fields do not close exactly over the body.
Error parse_body(PacketType type, std::uint8_t seq_no,
                 std::span<const std::uint8_t> body, bool check_enums,
                 ParseResult& result) noexcept;

// Validate fixed enumeration fields for a parsed body.
Error validate_enums(BodyKind kind, std::span<const std::uint8_t> fixed) noexcept;

}  // namespace tacacspp::detail
