#ifndef OBJVERIFY_FORMAT_LAYOUTS_HPP
#define OBJVERIFY_FORMAT_LAYOUTS_HPP

#include <cstdint>

#include "objverify/object_verifier.hpp"

namespace objverify::detail {

// ---------------------------------------------------------------------------
// IBM XCOFF64 (AIX 64-bit PowerPC relocatable objects).  All multi-byte
// fields are big-endian.
// ---------------------------------------------------------------------------

inline constexpr std::uint16_t kXcoff64Magic = 0x01F7;

inline constexpr std::uint64_t kXcoff64FileHeaderSize = 24;
inline constexpr std::uint64_t kXcoff64SectionHeaderSize = 72;
inline constexpr std::uint64_t kXcoff64SymbolEntrySize = 24;
inline constexpr std::uint64_t kXcoff64AuxEntrySize = 24;
inline constexpr std::uint64_t kXcoff64RelocEntrySize = 12;
inline constexpr std::uint64_t kXcoff64LineEntrySize = 12;
inline constexpr std::uint64_t kXcoff64AuxHeaderSize = 72;

// File header field offsets.
inline constexpr std::uint64_t kXcoff64FhMagic = 0;
inline constexpr std::uint64_t kXcoff64FhSectionCount = 2;
inline constexpr std::uint64_t kXcoff64FhTimestamp = 4;
inline constexpr std::uint64_t kXcoff64FhSymbolPtr = 8;
inline constexpr std::uint64_t kXcoff64FhSymbolCount = 16;
inline constexpr std::uint64_t kXcoff64FhAuxHeaderSize = 20;
inline constexpr std::uint64_t kXcoff64FhFlags = 22;

// Section header field offsets.
inline constexpr std::uint64_t kXcoff64ShName = 0;       // 8 bytes
inline constexpr std::uint64_t kXcoff64ShPhysicalAddr = 8;
inline constexpr std::uint64_t kXcoff64ShVirtualAddr = 16;
inline constexpr std::uint64_t kXcoff64ShSize = 24;
inline constexpr std::uint64_t kXcoff64ShDataPtr = 32;
inline constexpr std::uint64_t kXcoff64ShRelocPtr = 40;
inline constexpr std::uint64_t kXcoff64ShLinePtr = 48;
inline constexpr std::uint64_t kXcoff64ShRelocCount = 56;
inline constexpr std::uint64_t kXcoff64ShLineCount = 60;
inline constexpr std::uint64_t kXcoff64ShFlags = 64;

// Symbol entry field offsets.
inline constexpr std::uint64_t kXcoff64SyName = 0;       // 8 bytes
inline constexpr std::uint64_t kXcoff64SyValue = 8;
inline constexpr std::uint64_t kXcoff64SySection = 16;   // signed 32-bit
inline constexpr std::uint64_t kXcoff64SyType = 20;
inline constexpr std::uint64_t kXcoff64SyClass = 22;
inline constexpr std::uint64_t kXcoff64SyAuxCount = 23;

// Relocation entry field offsets.
inline constexpr std::uint64_t kXcoff64RelVirtualAddr = 0;  // 64-bit
inline constexpr std::uint64_t kXcoff64RelInfo = 8;         // 32-bit
inline constexpr std::uint32_t kXcoff64RelSymbolMask = 0xFFFF0000u;
inline constexpr std::uint32_t kXcoff64RelSymbolShift = 16;

// Reserved symbol indices that name no symbol table entry.
inline constexpr std::uint16_t kXcoff64SymDebug = 0xFFFE;
inline constexpr std::uint16_t kXcoff64SymAbsolute = 0xFFFF;

// Storage class of a file-descriptor auxiliary symbol.
inline constexpr std::uint8_t kXcoff64ClassFile = 103;  // C_FILE

// ---------------------------------------------------------------------------
// ECOFF (MIPS / Alpha) relocatable objects.  Endianness derives from magic.
// On-disk record sizes follow the canonical MIPS symbolic header layout.
// ---------------------------------------------------------------------------

inline constexpr std::uint64_t kEcoffFileHeaderSize = 20;
inline constexpr std::uint64_t kEcoffSectionHeaderSize = 40;
inline constexpr std::uint64_t kEcoffRelocEntrySize = 10;
inline constexpr std::uint64_t kEcoffLineEntrySize = 8;
inline constexpr std::uint64_t kEcoffSymbolicHeaderSize = 104;  // HDRR
inline constexpr std::uint64_t kEcoffLocalSymbolSize = 16;     // SYMR
inline constexpr std::uint64_t kEcoffExternalSymbolSize = 24;  // EXTR
inline constexpr std::uint64_t kEcoffFileDescriptorSize = 72;  // FDR
inline constexpr std::uint64_t kEcoffProcedureDescriptorSize = 44;  // PDR
inline constexpr std::uint64_t kEcoffAuxEntrySize = 12;       // AUXTR
inline constexpr std::uint64_t kEcoffOptimizationEntrySize = 128;  // OPTR

// File header field offsets.
inline constexpr std::uint64_t kEcoffFhMagic = 0;
inline constexpr std::uint64_t kEcoffFhSectionCount = 2;
inline constexpr std::uint64_t kEcoffFhTimestamp = 4;
inline constexpr std::uint64_t kEcoffFhSymbolPtr = 8;
inline constexpr std::uint64_t kEcoffFhSymbolCount = 12;
inline constexpr std::uint64_t kEcoffFhOptionalHeaderSize = 16;
inline constexpr std::uint64_t kEcoffFhFlags = 18;

// Section header field offsets.
inline constexpr std::uint64_t kEcoffShName = 0;          // 8 bytes
inline constexpr std::uint64_t kEcoffShPhysicalAddr = 8;
inline constexpr std::uint64_t kEcoffShVirtualAddr = 12;
inline constexpr std::uint64_t kEcoffShSize = 16;
inline constexpr std::uint64_t kEcoffShDataPtr = 20;
inline constexpr std::uint64_t kEcoffShRelocPtr = 24;
inline constexpr std::uint64_t kEcoffShLinePtr = 28;
inline constexpr std::uint64_t kEcoffShRelocCount = 32;
inline constexpr std::uint64_t kEcoffShLineCount = 36;

// Relocation entry field offsets.
inline constexpr std::uint64_t kEcoffRelVirtualAddr = 0;
inline constexpr std::uint64_t kEcoffRelSymbolIndex = 4;  // signed 32-bit
inline constexpr std::uint64_t kEcoffRelType = 8;         // 16-bit

// Symbolic header (HDRR) field offsets, all 32-bit.
inline constexpr std::uint64_t kEcoffHdrLineCount = 36;        // iMaxLine
inline constexpr std::uint64_t kEcoffHdrLineBytes = 40;        // cbLine
inline constexpr std::uint64_t kEcoffHdrLineOffset = 44;       // cbLineOffset
inline constexpr std::uint64_t kEcoffHdrLocalOffset = 48;      // cbSymOffset
inline constexpr std::uint64_t kEcoffHdrMaxLocalSymbol = 52;   // isymMax
inline constexpr std::uint64_t kEcoffHdrOptimizationOffset = 56;
inline constexpr std::uint64_t kEcoffHdrMaxOptimization = 60;  // ioptMax
inline constexpr std::uint64_t kEcoffHdrAuxiliaryOffset = 64;  // cbAuxOffset
inline constexpr std::uint64_t kEcoffHdrMaxAuxiliary = 68;     // iauxMax
inline constexpr std::uint64_t kEcoffHdrProcedureOffset = 72;  // cbPdOffset
inline constexpr std::uint64_t kEcoffHdrMaxProcedure = 76;     // ipdMax
inline constexpr std::uint64_t kEcoffHdrFileDescriptorOffset = 80;
inline constexpr std::uint64_t kEcoffHdrMaxFileDescriptor = 84;  // ifdMax
inline constexpr std::uint64_t kEcoffHdrExternalOffset = 88;   // cbExtOffset
inline constexpr std::uint64_t kEcoffHdrMaxExternal = 92;      // iextMax
inline constexpr std::uint64_t kEcoffHdrStringSize = 96;       // cbSs
inline constexpr std::uint64_t kEcoffHdrStringBase = 100;      // issBase

// FDR field offsets.
inline constexpr std::uint64_t kEcoffFdrStringIndex = 4;    // f_iss
inline constexpr std::uint64_t kEcoffFdrFirstLocalSymbol = 16;  // f_isym
inline constexpr std::uint64_t kEcoffFdrFirstLine = 20;     // f_iline
inline constexpr std::uint64_t kEcoffFdrFirstAux = 28;      // f_iaux
inline constexpr std::uint64_t kEcoffFdrRelativeFd = 32;    // f_rfd
inline constexpr std::uint64_t kEcoffFdrLastLocalSymbol = 44;  // f_isymMax
inline constexpr std::uint64_t kEcoffFdrLastAux = 52;       // f_iauxMax
inline constexpr std::uint64_t kEcoffFdrStringBase = 60;    // f_issBase
inline constexpr std::uint64_t kEcoffFdrStringBytes = 64;   // f_cbSs

// SYMR / EXTR string-space index offset.
inline constexpr std::uint64_t kEcoffSymStringIndex = 0;

// f_rfd value indicating a root translation unit with no parent.
inline constexpr std::uint32_t kEcoffRootFile = 0xFFFFFFFFu;

struct MagicInfo {
  std::uint16_t magic;
  Endianness endianness;
  Machine machine;
};

// Supported ECOFF magic values.  MIPS supports both byte orders; Alpha is
// always little-endian.
inline constexpr MagicInfo kEcoffMagics[] = {
    {0x0160, Endianness::Big, Machine::Mips},
    {0x0166, Endianness::Big, Machine::Mips},
    {0x0162, Endianness::Little, Machine::Mips},
    {0x0168, Endianness::Little, Machine::Mips},
    {0x0183, Endianness::Little, Machine::Alpha},
    {0x0184, Endianness::Little, Machine::Alpha},
};

}  // namespace objverify::detail

#endif  // OBJVERIFY_FORMAT_LAYOUTS_HPP
