#include <cstdint>
#include <vector>

#include "bounded_reader.hpp"
#include "format_layouts.hpp"
#include "objverify/object_verifier.hpp"
#include "test_builder.hpp"
#include "test_registry.hpp"

using namespace objverify;
using namespace objverify::detail;
using objverify::test::ImageBuilder;

namespace {

constexpr std::uint64_t kSectionOffset = 128;
constexpr std::uint64_t kSectionHeaderOffset =
    kXcoff64FileHeaderSize;  // no auxiliary header
constexpr std::uint64_t kRelocOffset = 160;
constexpr std::uint64_t kSymbolOffset = 192;

ImageBuilder minimal_xcoff64() {
  ImageBuilder image(Endianness::Big);

  image.write_u16(kXcoff64FhMagic, kXcoff64Magic);
  image.write_u16(kXcoff64FhSectionCount, 1);
  image.write_u64(kXcoff64FhSymbolPtr, kSymbolOffset);
  image.write_u32(kXcoff64FhSymbolCount, 1);
  image.write_u16(kXcoff64FhAuxHeaderSize, 0);

  image.write_inline_name(kSectionHeaderOffset + kXcoff64ShName, ".text");
  image.write_u64(kSectionHeaderOffset + kXcoff64ShSize, 8);
  image.write_u64(kSectionHeaderOffset + kXcoff64ShDataPtr, kSectionOffset);
  image.write_u64(kSectionHeaderOffset + kXcoff64ShRelocPtr, kRelocOffset);
  image.write_u32(kSectionHeaderOffset + kXcoff64ShRelocCount, 1);
  image.write_u64(kSectionHeaderOffset + kXcoff64ShLinePtr, 0);
  image.write_u32(kSectionHeaderOffset + kXcoff64ShLineCount, 0);

  // One reloc pointing at symbol index 0.
  image.write_u64(kRelocOffset + kXcoff64RelVirtualAddr, 0);
  image.write_u32(kRelocOffset + kXcoff64RelInfo, 0x0000001Fu);

  // One symbol with an inline name, no auxiliaries.
  image.write_inline_name(kSymbolOffset + kXcoff64SyName, "main");
  image.write_u64(kSymbolOffset + kXcoff64SyValue, 0);
  image.write_i32(kSymbolOffset + kXcoff64SySection, 1);
  image.write_u8(kSymbolOffset + kXcoff64SyClass, 2);
  image.write_u8(kSymbolOffset + kXcoff64SyAuxCount, 0);

  // String table: size word plus a trailing NUL byte.
  const std::uint64_t string_offset =
      kSymbolOffset + kXcoff64SymbolEntrySize;
  image.write_u32(string_offset, 5);
  image.write_u8(string_offset + 4, 0);

  image.ensure(256, 1);
  return image;
}

}  // namespace

TEST_CASE(xcoff64_minimal_valid) {
  ImageBuilder image = minimal_xcoff64();
  const VerificationReport report = verify(image.span());
  REQUIRE(report.ok());
  REQUIRE(report.format == Format::Xcoff64);
  REQUIRE(report.endianness == Endianness::Big);
  REQUIRE(report.section_count == 1);
  REQUIRE(report.symbol_count == 1);
}

TEST_CASE(xcoff64_identify) {
  ImageBuilder image = minimal_xcoff64();
  REQUIRE(identify(image.span()) == Format::Xcoff64);
}

TEST_CASE(xcoff64_truncated_header) {
  ImageBuilder image = minimal_xcoff64();
  image.truncate(10);
  REQUIRE(verify(image.span()).status == Status::Truncated);
}

TEST_CASE(xcoff64_bad_magic) {
  ImageBuilder image = minimal_xcoff64();
  image.write_u16(kXcoff64FhMagic, 0x1234);
  REQUIRE(verify(image.span()).status == Status::BadMagic);
}

TEST_CASE(xcoff64_aux_header_overrun) {
  ImageBuilder image = minimal_xcoff64();
  // Forge an auxiliary header size that pushes the section table past EOF.
  image.write_u16(kXcoff64FhAuxHeaderSize, 0x1000);
  REQUIRE(verify(image.span()).status == Status::HeaderOverflow);
}

TEST_CASE(xcoff64_section_table_overrun) {
  ImageBuilder image = minimal_xcoff64();
  image.write_u16(kXcoff64FhSectionCount, 100);
  REQUIRE(verify(image.span()).status == Status::TableOverflow);
}

TEST_CASE(xcoff64_data_reloc_overlap) {
  ImageBuilder image = minimal_xcoff64();
  // Move section data so it aliases the relocation table.
  image.write_u64(kSectionHeaderOffset + kXcoff64ShDataPtr, kRelocOffset);
  image.write_u64(kSectionHeaderOffset + kXcoff64ShSize, 12);
  REQUIRE(verify(image.span()).status == Status::OverlappingRegions);
}

TEST_CASE(xcoff64_symbol_table_overrun) {
  ImageBuilder image = minimal_xcoff64();
  const std::uint64_t late_symbol_offset = image.span().size() - 8;
  image.write_u64(kXcoff64FhSymbolPtr, late_symbol_offset);
  image.write_u32(kXcoff64FhSymbolCount, 2);
  const VerificationReport report = verify(image.span());
  REQUIRE((report.status == Status::Truncated ||
           report.status == Status::TableOverflow));
}

TEST_CASE(xcoff64_auxiliary_walk_past_end) {
  ImageBuilder image = minimal_xcoff64();
  // Single symbol claims auxiliaries that do not exist.
  image.write_u8(kSymbolOffset + kXcoff64SyAuxCount, 3);
  REQUIRE(verify(image.span()).status == Status::BadAuxiliaryEntry);
}

TEST_CASE(xcoff64_unresolved_relocation) {
  ImageBuilder image = minimal_xcoff64();
  // Reloc symbol index 42 while only one symbol exists.
  image.write_u32(kRelocOffset + kXcoff64RelInfo, 0x2A00001Fu);
  REQUIRE(verify(image.span()).status == Status::UnresolvedRelocation);
}

TEST_CASE(xcoff64_reserved_relocation_indices_accepted) {
  ImageBuilder image = minimal_xcoff64();
  image.write_u32(kRelocOffset + kXcoff64RelInfo,
                  static_cast<std::uint32_t>(kXcoff64SymAbsolute) << 16);
  REQUIRE(verify(image.span()).ok());
  image.write_u32(kRelocOffset + kXcoff64RelInfo,
                  static_cast<std::uint32_t>(kXcoff64SymDebug) << 16);
  REQUIRE(verify(image.span()).ok());
}

TEST_CASE(xcoff64_string_table_missing_nul) {
  ImageBuilder image = minimal_xcoff64();
  const std::uint64_t string_offset =
      kSymbolOffset + kXcoff64SymbolEntrySize;
  image.write_u32(string_offset, 8);
  image.write_u8(string_offset + 7, 'X');
  REQUIRE(verify(image.span()).status == Status::UnterminatedString);
}

TEST_CASE(xcoff64_long_name_string_reference) {
  ImageBuilder image = minimal_xcoff64();
  const std::uint64_t string_offset =
      kSymbolOffset + kXcoff64SymbolEntrySize;
  // String table: size 12, string at offset 4 ("abc", NUL at 8).
  image.write_u32(string_offset, 12);
  image.write_u8(string_offset + 4, 'a');
  image.write_u8(string_offset + 5, 'b');
  image.write_u8(string_offset + 6, 'c');
  image.write_u8(string_offset + 7, 0);
  // Section name references offset 4 in the string table.
  image.write_u32(kSectionHeaderOffset + kXcoff64ShName, 0);
  image.write_u32(kSectionHeaderOffset + kXcoff64ShName + 4, 4);
  REQUIRE(verify(image.span()).ok());
}

TEST_CASE(xcoff64_long_name_out_of_range) {
  ImageBuilder image = minimal_xcoff64();
  const std::uint64_t string_offset =
      kSymbolOffset + kXcoff64SymbolEntrySize;
  image.write_u32(string_offset, 12);
  image.write_u32(kSectionHeaderOffset + kXcoff64ShName, 0);
  image.write_u32(kSectionHeaderOffset + kXcoff64ShName + 4, 100);
  REQUIRE(verify(image.span()).status == Status::UnterminatedString);
}
