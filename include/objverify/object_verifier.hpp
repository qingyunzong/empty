// SPDX-License-Identifier: MIT
//
// Read-only verifier for relocatable IBM XCOFF64 and MIPS/Alpha ECOFF
// object containers.
//
// The verifier never owns or copies the image: callers hand it a contiguous
// byte span that must remain valid for the duration of the call.  Every
// multi-byte decode is bounds-checked against the span so a malformed header
// geometry can never drive an out-of-range read.  The API is a collection of
// pure functions over immutable input and is safe to invoke concurrently from
// multiple threads on distinct (or identical) spans.

#ifndef OBJVERIFY_OBJECT_VERIFIER_HPP
#define OBJVERIFY_OBJECT_VERIFIER_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace objverify {

// Identified on-disk container family.
enum class Format : std::uint8_t {
  Unknown = 0,
  Xcoff64,
  Ecoff,
};

// Byte ordering inferred from the magic number.
enum class Endianness : std::uint8_t {
  Unknown = 0,
  Big,
  Little,
};

// Machine family for ECOFF variants.  XCOFF64 always reports PowerPc.
enum class Machine : std::uint8_t {
  Unknown = 0,
  PowerPc,
  Mips,
  Alpha,
};

// Exhaustive failure classification.  Values are stable so engine callers can
// branch on them without parsing the human readable message.
enum class Status : std::uint16_t {
  Ok = 0,
  Truncated,              // A declared region extends past end of image.
  BadMagic,               // Magic does not name a supported container.
  HeaderOverflow,         // Auxiliary/optional header overruns section table.
  TableOverflow,          // Section or symbol table overruns the image.
  OverlappingRegions,     // Two declared data regions occupy shared bytes.
  BadStringTable,         // String table geometry or terminator is invalid.
  UnterminatedString,     // A referenced string lacks a NUL inside its table.
  BadAuxiliaryEntry,      // Auxiliary entry index walks outside the symbols.
  AuxiliaryCycle,         // Auxiliary linkage forms a reachable cycle.
  BadRelocation,          // Relocation entry is malformed.
  UnresolvedRelocation,   // Relocation names a symbol that does not exist.
  BadSymbolReference,     // ECOFF symbol/string/section index is out of range.
  SymbolTableCycle,       // ECOFF file descriptor graph contains a cycle.
  UnsupportedVariant,     // Recognised family with an unsupported encoding.
  InternalError,          // Defensive guard tripped; should be unreachable.
};

struct VerificationReport {
  Status status = Status::Ok;
  Format format = Format::Unknown;
  Endianness endianness = Endianness::Unknown;
  Machine machine = Machine::Unknown;
  std::size_t image_size = 0;
  std::size_t section_count = 0;
  std::size_t symbol_count = 0;
  // Offset of the first invalid byte, or SIZE_MAX when not applicable.
  std::size_t failing_offset = static_cast<std::size_t>(-1);
  // Null-terminated diagnostic fragment; never dereferences the image.
  const char* detail = "ok";

  [[nodiscard]] bool ok() const noexcept { return status == Status::Ok; }
  explicit operator bool() const noexcept { return ok(); }
};

// Identify a container without performing full validation.  Never throws and
// never reads beyond the supplied span.  Returns Format::Unknown on a short or
// unrecognised image.
[[nodiscard]] Format identify(std::span<const std::uint8_t> image) noexcept;

// Full structural verification.  The returned report is self-contained; the
// input span is not retained.
[[nodiscard]] VerificationReport
verify(std::span<const std::uint8_t> image) noexcept;

// Convenience overload for callers that store raw bytes elsewhere.
[[nodiscard]] VerificationReport verify(const void* data,
                                        std::size_t size) noexcept;

// Stable, short textual name for a status code.
[[nodiscard]] std::string_view to_string(Status status) noexcept;
[[nodiscard]] std::string_view to_string(Format format) noexcept;

}  // namespace objverify

#endif  // OBJVERIFY_OBJECT_VERIFIER_HPP
