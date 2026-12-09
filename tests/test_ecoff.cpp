#include <cstdint>
#include <vector>

#include "format_layouts.hpp"
#include "objverify/object_verifier.hpp"
#include "test_builder.hpp"
#include "test_registry.hpp"

using namespace objverify;
using namespace objverify::detail;
using objverify::test::ImageBuilder;

namespace {

constexpr std::uint16_t kMagic = 0x0162;  // MIPS little-endian ECOFF
constexpr std::uint64_t kSectionDataOffset = 128;
constexpr std::uint64_t kRelocOffset = 160;
constexpr std::uint64_t kHdrrOffset = 256;
constexpr std::uint64_t kLocalSymbolOffset = 512;
constexpr std::uint64_t kFdrOffset = 1100;
constexpr std::uint64_t kExtOffset = 1300;
constexpr std::uint64_t kStringOffset = 1400;

ImageBuilder minimal_ecoff() {
  ImageBuilder image(Endianness::Little);

  image.write_u16(kEcoffFhMagic, kMagic);
  image.write_u16(kEcoffFhSectionCount, 1);
  image.write_u32(kEcoffFhSymbolPtr, static_cast<std::uint32_t>(kHdrrOffset));
  image.write_u32(kEcoffFhSymbolCount, 1);
  image.write_u16(kEcoffFhOptionalHeaderSize, 0);

  image.write_inline_name(kEcoffSectionHeaderSize * 0 +
                              kEcoffFileHeaderSize + kEcoffShName,
                          ".text");
  const std::uint64_t sh = kEcoffFileHeaderSize;
  image.write_u32(sh + kEcoffShSize, 8);
  image.write_u32(sh + kEcoffShDataPtr,
                  static_cast<std::uint32_t>(kSectionDataOffset));
  image.write_u32(sh + kEcoffShRelocPtr,
                  static_cast<std::uint32_t>(kRelocOffset));
  image.write_u32(sh + kEcoffShRelocCount, 1);
  image.write_u32(sh + kEcoffShLinePtr, 0);
  image.write_u32(sh + kEcoffShLineCount, 0);

  // One local symbol referenced by the relocation.
  image.write_u32(kRelocOffset + kEcoffRelVirtualAddr, 0);
  image.write_i32(kRelocOffset + kEcoffRelSymbolIndex, 0);
  image.write_u16(kRelocOffset + kEcoffRelType, 7);

  // HDRR with one local symbol, everything else empty.
  image.write_u32(kHdrrOffset + kEcoffHdrLocalOffset,
                  static_cast<std::uint32_t>(kLocalSymbolOffset));
  image.write_u32(kHdrrOffset + kEcoffHdrOptimizationOffset, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrProcedureOffset, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrAuxiliaryOffset, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrFileDescriptorOffset,
                  static_cast<std::uint32_t>(kFdrOffset));
  image.write_u32(kHdrrOffset + kEcoffHdrExternalOffset,
                  static_cast<std::uint32_t>(kExtOffset));
  image.write_u32(kHdrrOffset + kEcoffHdrLineOffset, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrMaxLocalSymbol, 1);
  image.write_u32(kHdrrOffset + kEcoffHdrMaxOptimization, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrMaxAuxiliary, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrMaxFileDescriptor, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrMaxExternal, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrMaxProcedure, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrLineCount, 0);
  image.write_u32(kHdrrOffset + kEcoffHdrStringSize, 4);
  image.write_u32(kHdrrOffset + kEcoffHdrStringBase,
                  static_cast<std::uint32_t>(kStringOffset));

  // Local symbol: empty string index 0 (NUL byte).
  image.write_u32(kLocalSymbolOffset + kEcoffSymStringIndex, 0);

  // String space of 4 bytes, all zero (contains NUL terminator).
  image.write_u32(kStringOffset, 0);

  image.ensure(1600, 1);
  return image;
}

}  // namespace

TEST_CASE(ecoff_minimal_valid) {
  ImageBuilder image = minimal_ecoff();
  const VerificationReport report = verify(image.span());
  REQUIRE(report.ok());
  REQUIRE(report.format == Format::Ecoff);
  REQUIRE(report.endianness == Endianness::Little);
  REQUIRE(report.machine == Machine::Mips);
}

TEST_CASE(ecoff_identify_big_endian) {
  ImageBuilder image(Endianness::Big);
  image.write_u16(0, 0x0160);
  image.ensure(64, 1);
  REQUIRE(identify(image.span()) == Format::Ecoff);
}

TEST_CASE(ecoff_bad_magic) {
  ImageBuilder image = minimal_ecoff();
  image.write_u16(kEcoffFhMagic, 0x4321);
  REQUIRE(verify(image.span()).status == Status::BadMagic);
}

TEST_CASE(ecoff_optional_header_overrun) {
  ImageBuilder image = minimal_ecoff();
  image.write_u16(kEcoffFhOptionalHeaderSize, 0x1000);
  REQUIRE(verify(image.span()).status == Status::HeaderOverflow);
}

TEST_CASE(ecoff_data_reloc_overlap) {
  ImageBuilder image = minimal_ecoff();
  const std::uint64_t sh = kEcoffFileHeaderSize;
  image.write_u32(sh + kEcoffShDataPtr,
                  static_cast<std::uint32_t>(kRelocOffset));
  image.write_u32(sh + kEcoffShSize, 10);
  REQUIRE(verify(image.span()).status == Status::OverlappingRegions);
}

TEST_CASE(ecoff_unresolved_local_relocation) {
  ImageBuilder image = minimal_ecoff();
  image.write_i32(kRelocOffset + kEcoffRelSymbolIndex, 5);
  REQUIRE(verify(image.span()).status == Status::UnresolvedRelocation);
}

TEST_CASE(ecoff_unresolved_external_relocation) {
  ImageBuilder image = minimal_ecoff();
  image.write_i32(kRelocOffset + kEcoffRelSymbolIndex, -1);
  REQUIRE(verify(image.span()).status == Status::UnresolvedRelocation);
}

TEST_CASE(ecoff_external_relocation_resolves) {
  ImageBuilder image = minimal_ecoff();
  // Declare one external symbol and reference external index 0.
  image.write_u32(kHdrrOffset + kEcoffHdrMaxExternal, 1);
  image.write_u32(kExtOffset + kEcoffSymStringIndex, 0);
  image.write_i32(kRelocOffset + kEcoffRelSymbolIndex, -1);
  REQUIRE(verify(image.span()).ok());
}

TEST_CASE(ecoff_string_space_missing_nul) {
  ImageBuilder image = minimal_ecoff();
  image.write_u32(kStringOffset, 0x58585858u);
  REQUIRE(verify(image.span()).status == Status::UnterminatedString);
}

TEST_CASE(ecoff_fdr_parent_out_of_range) {
  ImageBuilder image = minimal_ecoff();
  image.ensure(2048, 1);
  image.write_u32(kHdrrOffset + kEcoffHdrMaxFileDescriptor, 2);
  image.write_u32(kFdrOffset + kEcoffFdrRelativeFd, 7);
  image.write_u32(kFdrOffset + kEcoffFdrStringIndex, 0);
  image.write_u32(kFdrOffset + kEcoffFileDescriptorSize +
                      kEcoffFdrRelativeFd,
                  kEcoffRootFile);
  image.write_u32(kFdrOffset + kEcoffFileDescriptorSize +
                      kEcoffFdrStringIndex,
                  0);
  REQUIRE(verify(image.span()).status == Status::BadSymbolReference);
}

TEST_CASE(ecoff_fdr_self_cycle) {
  ImageBuilder image = minimal_ecoff();
  image.write_u32(kHdrrOffset + kEcoffHdrMaxFileDescriptor, 1);
  image.write_u32(kFdrOffset + kEcoffFdrRelativeFd, 0);
  image.write_u32(kFdrOffset + kEcoffFdrStringIndex, 0);
  image.ensure(kFdrOffset + kEcoffFileDescriptorSize, 1);
  REQUIRE(verify(image.span()).status == Status::SymbolTableCycle);
}

TEST_CASE(ecoff_fdr_two_node_cycle) {
  ImageBuilder image = minimal_ecoff();
  image.write_u32(kHdrrOffset + kEcoffHdrMaxFileDescriptor, 2);
  image.write_u32(kFdrOffset + kEcoffFdrRelativeFd, 1);
  image.write_u32(kFdrOffset + kEcoffFdrStringIndex, 0);
  image.write_u32(kFdrOffset + kEcoffFileDescriptorSize +
                      kEcoffFdrRelativeFd,
                  0);
  image.write_u32(kFdrOffset + kEcoffFileDescriptorSize +
                      kEcoffFdrStringIndex,
                  0);
  REQUIRE(verify(image.span()).status == Status::SymbolTableCycle);
}

TEST_CASE(ecoff_fdr_chain_valid) {
  ImageBuilder image = minimal_ecoff();
  image.write_u32(kHdrrOffset + kEcoffHdrMaxFileDescriptor, 2);
  image.write_u32(kFdrOffset + kEcoffFdrRelativeFd, 1);
  image.write_u32(kFdrOffset + kEcoffFdrStringIndex, 0);
  image.write_u32(kFdrOffset + kEcoffFileDescriptorSize +
                      kEcoffFdrRelativeFd,
                  kEcoffRootFile);
  image.write_u32(kFdrOffset + kEcoffFileDescriptorSize +
                      kEcoffFdrStringIndex,
                  0);
  REQUIRE(verify(image.span()).ok());
}

TEST_CASE(ecoff_fdr_string_index_out_of_range) {
  ImageBuilder image = minimal_ecoff();
  image.write_u32(kHdrrOffset + kEcoffHdrMaxFileDescriptor, 1);
  image.write_u32(kFdrOffset + kEcoffFdrRelativeFd, kEcoffRootFile);
  image.write_u32(kFdrOffset + kEcoffFdrStringIndex, 100);
  REQUIRE(verify(image.span()).status == Status::BadSymbolReference);
}
