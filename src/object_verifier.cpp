#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "bounded_reader.hpp"
#include "format_layouts.hpp"
#include "objverify/object_verifier.hpp"
#include "verifiers.hpp"

namespace objverify {

using detail::BoundedReader;
using detail::kEcoffMagics;
using detail::kXcoff64Magic;

Format identify(std::span<const std::uint8_t> image) noexcept {
  if (image.size() < 2) {
    return Format::Unknown;
  }
  BoundedReader big(image, Endianness::Big);
  BoundedReader little(image, Endianness::Little);
  std::uint16_t big_magic = 0;
  std::uint16_t little_magic = 0;
  static_cast<void>(big.u16(0, big_magic));
  static_cast<void>(little.u16(0, little_magic));

  if (big_magic == kXcoff64Magic) {
    return Format::Xcoff64;
  }
  for (const detail::MagicInfo& candidate : kEcoffMagics) {
    const std::uint16_t observed =
        candidate.endianness == Endianness::Big ? big_magic : little_magic;
    if (candidate.magic == observed) {
      return Format::Ecoff;
    }
  }
  return Format::Unknown;
}

VerificationReport verify(std::span<const std::uint8_t> image) noexcept {
  const Format format = identify(image);
  switch (format) {
    case Format::Xcoff64:
      return detail::verify_xcoff64(image);
    case Format::Ecoff:
      return detail::verify_ecoff(image);
    case Format::Unknown:
      break;
  }
  VerificationReport report;
  report.status = Status::BadMagic;
  report.image_size = image.size();
  report.detail = "unrecognised or unsupported object container";
  return report;
}

VerificationReport verify(const void* data, std::size_t size) noexcept {
  if (data == nullptr && size != 0) {
    VerificationReport report;
    report.status = Status::InternalError;
    report.image_size = size;
    report.detail = "null data with non-zero size";
    return report;
  }
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  return verify(std::span<const std::uint8_t>(bytes, size));
}

std::string_view to_string(Status status) noexcept {
  switch (status) {
    case Status::Ok:
      return "ok";
    case Status::Truncated:
      return "truncated";
    case Status::BadMagic:
      return "bad_magic";
    case Status::HeaderOverflow:
      return "header_overflow";
    case Status::TableOverflow:
      return "table_overflow";
    case Status::OverlappingRegions:
      return "overlapping_regions";
    case Status::BadStringTable:
      return "bad_string_table";
    case Status::UnterminatedString:
      return "unterminated_string";
    case Status::BadAuxiliaryEntry:
      return "bad_auxiliary_entry";
    case Status::AuxiliaryCycle:
      return "auxiliary_cycle";
    case Status::BadRelocation:
      return "bad_relocation";
    case Status::UnresolvedRelocation:
      return "unresolved_relocation";
    case Status::BadSymbolReference:
      return "bad_symbol_reference";
    case Status::SymbolTableCycle:
      return "symbol_table_cycle";
    case Status::UnsupportedVariant:
      return "unsupported_variant";
    case Status::InternalError:
      return "internal_error";
  }
  return "unknown_status";
}

std::string_view to_string(Format format) noexcept {
  switch (format) {
    case Format::Xcoff64:
      return "xcoff64";
    case Format::Ecoff:
      return "ecoff";
    case Format::Unknown:
      return "unknown";
  }
  return "unknown_format";
}

}  // namespace objverify
