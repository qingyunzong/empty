#pragma once

// Zero-dependency, embeddable C++17 ASN.1 PER kernel (ITU-T X.691).
//
// Public entry points:
//   per::BitWriter / per::BitReader   bit-level MSB-first buffers
//   per::writeConstrainedInteger ...   primitive PER encoders/decoders
//   per::Codec                          runtime schema-driven SEQUENCE/CHOICE
//
// Build the `per_kernel` static library (src/per_codec.cpp,
// src/schema_codec.cpp) or compile those two translation units directly into
// an embedding target. No third-party headers or libraries are required.

#include "per/bit_buffer.hpp"
#include "per/error.hpp"
#include "per/per_codec.hpp"
#include "per/schema.hpp"

namespace per {

// Kernel version (semantic-ish).
inline constexpr const char* kVersion = "1.0.0";

}  // namespace per
