#include <cstdint>
#include <vector>

#include "bounded_reader.hpp"
#include "format_layouts.hpp"
#include "verifier_common.hpp"

namespace objverify::detail {
namespace {

using Verification = VerificationReport;

Verification reject(Status status, std::size_t image_size,
                    const char* detail,
                    std::size_t offset = static_cast<std::size_t>(-1)) {
  return fail(status, Format::Xcoff64, Endianness::Big, Machine::PowerPc,
              image_size, detail, offset);
}

// XCOFF names are either inline NUL-padded 8-byte names or a 4-byte zero
// prefix followed by a string-table offset.
bool validate_name_reference(const BoundedReader& reader,
                             std::uint64_t name_field_offset,
                             const Region& string_table,
                             std::size_t* failing_offset) {
  std::uint32_t prefix;
  if (!reader.u32(name_field_offset, prefix)) {
    *failing_offset = BoundedReader::saturate(name_field_offset);
    return false;
  }
  if (prefix != 0) {
    for (std::uint64_t index = 0; index < 8; ++index) {
      std::uint8_t value;
      if (!reader.byte_at(name_field_offset + index, value)) {
        *failing_offset = BoundedReader::saturate(name_field_offset + index);
        return false;
      }
      if (value == 0) {
        return true;
      }
    }
    *failing_offset = BoundedReader::saturate(name_field_offset);
    return false;
  }

  std::uint32_t table_offset;
  if (!reader.u32(name_field_offset + 4, table_offset)) {
    *failing_offset = BoundedReader::saturate(name_field_offset + 4);
    return false;
  }
  if (table_offset < 4) {
    *failing_offset = BoundedReader::saturate(name_field_offset + 4);
    return false;
  }
  if (string_table.size == 0) {
    *failing_offset = BoundedReader::saturate(name_field_offset + 4);
    return false;
  }
  return reader.has_nul_terminator(
      string_table, string_table.offset + table_offset, failing_offset);
}

bool validate_sections(
    const BoundedReader& reader, std::uint16_t section_count,
    std::uint64_t section_table_offset,
    std::vector<Region>& declared_regions,
    std::vector<Region>& reloc_regions,
    const Region& string_table, std::size_t image_size,
    Verification& report) {
  const auto table = make_region(section_table_offset, section_count,
                                 kXcoff64SectionHeaderSize);
  if (!table.has_value() || !reader.contains(*table)) {
    report = reject(Status::TableOverflow, image_size,
                    "section header table extends past end of image",
                    BoundedReader::saturate(section_table_offset));
    return false;
  }
  declared_regions.push_back(*table);

  for (std::uint16_t index = 0; index < section_count; ++index) {
    const std::uint64_t header =
        section_table_offset +
        static_cast<std::uint64_t>(index) * kXcoff64SectionHeaderSize;

    std::uint64_t data_size;
    std::uint64_t data_ptr;
    std::uint32_t reloc_count;
    std::uint32_t line_count;
    std::uint64_t reloc_ptr;
    std::uint64_t line_ptr;
    if (!reader.u64(header + kXcoff64ShSize, data_size) ||
        !reader.u64(header + kXcoff64ShDataPtr, data_ptr) ||
        !reader.u32(header + kXcoff64ShRelocCount, reloc_count) ||
        !reader.u32(header + kXcoff64ShLineCount, line_count) ||
        !reader.u64(header + kXcoff64ShRelocPtr, reloc_ptr) ||
        !reader.u64(header + kXcoff64ShLinePtr, line_ptr)) {
      report = reject(Status::TableOverflow, image_size,
                      "section header field crosses image boundary",
                      BoundedReader::saturate(header));
      return false;
    }

    const auto data_region = make_region(data_ptr, data_size, 1);
    const auto reloc_region =
        make_region(reloc_ptr, reloc_count, kXcoff64RelocEntrySize);
    const auto line_region =
        make_region(line_ptr, line_count, kXcoff64LineEntrySize);
    if (!data_region.has_value() || !reloc_region.has_value() ||
        !line_region.has_value()) {
      report = reject(Status::TableOverflow, image_size,
                      "section table size multiplication overflows",
                      BoundedReader::saturate(header));
      return false;
    }

    std::size_t failing_offset = 0;
    if (!reader.contains(*data_region, &failing_offset) ||
        !reader.contains(*reloc_region, &failing_offset) ||
        !reader.contains(*line_region, &failing_offset)) {
      report = reject(Status::Truncated, image_size,
                      "section data, relocation or line region is truncated",
                      failing_offset);
      return false;
    }

    std::size_t name_failure = 0;
    if (!validate_name_reference(reader, header + kXcoff64ShName,
                                 string_table, &name_failure)) {
      report = reject(Status::UnterminatedString, image_size,
                      "section name lacks NUL or has bad string offset",
                      name_failure);
      return false;
    }

    reloc_regions.push_back(*reloc_region);
    declared_regions.push_back(*data_region);
    declared_regions.push_back(*reloc_region);
    declared_regions.push_back(*line_region);
  }
  return true;
}

bool validate_relocations(const BoundedReader& reader,
                          const std::vector<Region>& reloc_regions,
                          std::uint32_t symbol_count,
                          std::size_t image_size, Verification& report) {
  for (const Region& region : reloc_regions) {
    if (region.size == 0) {
      continue;
    }
    const std::uint64_t entries = region.size / kXcoff64RelocEntrySize;
    for (std::uint64_t index = 0; index < entries; ++index) {
      const std::uint64_t entry =
          region.offset + index * kXcoff64RelocEntrySize;
      std::uint32_t info;
      if (!reader.u32(entry + kXcoff64RelInfo, info)) {
        report = reject(Status::BadRelocation, image_size,
                        "relocation info field crosses image boundary",
                        BoundedReader::saturate(entry));
        return false;
      }
      const std::uint16_t symbol_index = static_cast<std::uint16_t>(
          (info & kXcoff64RelSymbolMask) >> kXcoff64RelSymbolShift);
      if (symbol_index == kXcoff64SymAbsolute ||
          symbol_index == kXcoff64SymDebug) {
        continue;
      }
      if (static_cast<std::uint32_t>(symbol_index) >= symbol_count) {
        report = reject(Status::UnresolvedRelocation, image_size,
                        "relocation references non-existent symbol",
                        BoundedReader::saturate(entry + kXcoff64RelInfo));
        return false;
      }
    }
  }
  return true;
}

}  // namespace

VerificationReport verify_xcoff64(
    std::span<const std::uint8_t> image) noexcept {
  const std::size_t image_size = image.size();
  BoundedReader reader(image, Endianness::Big);

  if (image_size < kXcoff64FileHeaderSize) {
    return reject(Status::Truncated, image_size,
                  "image shorter than XCOFF64 file header");
  }

  std::uint16_t magic;
  std::uint16_t section_count;
  std::uint16_t aux_header_size;
  std::uint32_t symbol_count;
  std::uint64_t symbol_ptr;
  if (!reader.u16(kXcoff64FhMagic, magic) ||
      !reader.u16(kXcoff64FhSectionCount, section_count) ||
      !reader.u16(kXcoff64FhAuxHeaderSize, aux_header_size) ||
      !reader.u32(kXcoff64FhSymbolCount, symbol_count) ||
      !reader.u64(kXcoff64FhSymbolPtr, symbol_ptr)) {
    return reject(Status::Truncated, image_size,
                  "file header field crosses image boundary");
  }
  if (magic != kXcoff64Magic) {
    return reject(Status::BadMagic, image_size, "unexpected XCOFF64 magic");
  }

  // Auxiliary header must fit between the fixed file header and the section
  // table origin.  This rejects a forged aux size that walks the parser past
  // the section table.
  const std::uint64_t section_table_offset =
      kXcoff64FileHeaderSize + aux_header_size;
  if (aux_header_size != 0 && section_table_offset > image_size) {
    return reject(Status::HeaderOverflow, image_size,
                  "auxiliary header reaches past end of image",
                  kXcoff64FileHeaderSize);
  }
  if (aux_header_size != 0) {
    std::size_t failing_offset = 0;
    if (!reader.contains(
            Region{kXcoff64FileHeaderSize, aux_header_size},
            &failing_offset)) {
      return reject(Status::HeaderOverflow, image_size,
                    "auxiliary header region is truncated", failing_offset);
    }
  }

  std::vector<Region> declared_regions;
  std::vector<Region> reloc_regions;
  declared_regions.push_back(Region{0, kXcoff64FileHeaderSize});
  if (aux_header_size != 0) {
    declared_regions.push_back(
        Region{kXcoff64FileHeaderSize, aux_header_size});
  }

  // String table is needed for long section/symbol names; compute it first
  // but keep its geometry validation independent of section parsing.
  const auto symbol_region =
      make_region(symbol_ptr, symbol_count, kXcoff64SymbolEntrySize);
  if (!symbol_region.has_value()) {
    return reject(Status::TableOverflow, image_size,
                  "symbol table size multiplication overflows");
  }
  std::size_t failing_offset = 0;
  if (!reader.contains(*symbol_region, &failing_offset)) {
    return reject(Status::Truncated, image_size,
                  "symbol table extends past end of image", failing_offset);
  }
  declared_regions.push_back(*symbol_region);

  Region string_table{0, 0};
  if (symbol_region->size != 0) {
    const std::uint64_t string_table_offset = symbol_region->end();
    if (string_table_offset >= image_size) {
      return reject(Status::BadStringTable, image_size,
                    "no space for string table size word",
                    BoundedReader::saturate(string_table_offset));
    }
    std::uint32_t string_table_size;
    if (!reader.u32(string_table_offset, string_table_size)) {
      return reject(Status::BadStringTable, image_size,
                    "string table size word crosses image boundary",
                    BoundedReader::saturate(string_table_offset));
    }
    if (string_table_size != 0 && string_table_size < 4) {
      return reject(Status::BadStringTable, image_size,
                    "string table size smaller than its size word",
                    BoundedReader::saturate(string_table_offset));
    }
    if (string_table_size >= 4) {
      string_table = Region{string_table_offset, string_table_size};
      if (!reader.contains(string_table, &failing_offset)) {
        return reject(Status::BadStringTable, image_size,
                      "declared string table extends past end of image",
                      failing_offset);
      }
      std::uint8_t last_byte;
      if (!reader.byte_at(string_table.end() - 1, last_byte)) {
        return reject(Status::BadStringTable, image_size,
                      "string table terminator byte unreadable",
                      BoundedReader::saturate(string_table.end() - 1));
      }
      if (last_byte != 0) {
        return reject(Status::UnterminatedString, image_size,
                      "string table lacks trailing NUL terminator",
                      BoundedReader::saturate(string_table.end() - 1));
      }
      declared_regions.push_back(string_table);
    }
  }

  Verification report;
  if (!validate_sections(reader, section_count, section_table_offset,
                         declared_regions, reloc_regions, string_table,
                         image_size, report)) {
    return report;
  }

  // Linear symbol/auxiliary walk with a visited bitmap.  Auxiliary counts that
  // would step past the final symbol are reported as bad auxiliary entries;
  // any linkage that revisits an index is reported as a cycle.
  std::vector<std::uint8_t> visited(symbol_count, 0);
  std::uint32_t cursor = 0;
  while (cursor < symbol_count) {
    if (visited[cursor] != 0) {
      return reject(Status::AuxiliaryCycle, image_size,
                    "symbol auxiliary linkage revisits an entry",
                    BoundedReader::saturate(
                        symbol_ptr +
                        static_cast<std::uint64_t>(cursor) *
                            kXcoff64SymbolEntrySize));
    }
    visited[cursor] = 1;
    const std::uint64_t entry =
        symbol_ptr + static_cast<std::uint64_t>(cursor) *
                         kXcoff64SymbolEntrySize;

    std::uint8_t storage_class;
    std::uint8_t aux_count;
    if (!reader.byte_at(entry + kXcoff64SyClass, storage_class) ||
        !reader.byte_at(entry + kXcoff64SyAuxCount, aux_count)) {
      return reject(Status::TableOverflow, image_size,
                    "symbol entry crosses image boundary",
                    BoundedReader::saturate(entry));
    }

    if (string_table.size != 0) {
      std::size_t name_failure = 0;
      if (!validate_name_reference(reader, entry + kXcoff64SyName,
                                   string_table, &name_failure)) {
        return reject(Status::UnterminatedString, image_size,
                      "symbol name lacks NUL or has bad string offset",
                      name_failure);
      }
    }

    const std::uint32_t next_index =
        static_cast<std::uint32_t>(cursor) + aux_count + 1u;
    if (aux_count != 0) {
      if (next_index > symbol_count) {
        return reject(Status::BadAuxiliaryEntry, image_size,
                      "auxiliary entry count walks past symbol table",
                      BoundedReader::saturate(entry));
      }
      if (storage_class == kXcoff64ClassFile) {
        // C_FILE auxiliary symbols encode a string-table offset at the start
        // of the auxiliary record; verify that it stays inside the table.
        const std::uint64_t aux_entry =
            entry + kXcoff64SymbolEntrySize;
        std::uint32_t string_offset;
        if (!reader.u32(aux_entry, string_offset)) {
          return reject(Status::BadAuxiliaryEntry, image_size,
                        "file auxiliary entry crosses image boundary",
                        BoundedReader::saturate(aux_entry));
        }
        if (string_table.size == 0 || string_offset < 4 ||
            !reader.has_nul_terminator(
                string_table, string_table.offset + string_offset,
                &failing_offset)) {
          return reject(Status::BadAuxiliaryEntry, image_size,
                        "file auxiliary string index is out of range",
                        BoundedReader::saturate(aux_entry));
        }
      }
    }
    cursor = next_index;
  }

  // Pairwise region overlap check: data, relocations, line numbers, the
  // symbol table and the string table must not share bytes.
  for (std::size_t outer = 0; outer < declared_regions.size(); ++outer) {
    for (std::size_t inner = outer + 1; inner < declared_regions.size();
         ++inner) {
      if (overlaps(declared_regions[outer], declared_regions[inner])) {
        return reject(Status::OverlappingRegions, image_size,
                      "declared object regions overlap",
                      BoundedReader::saturate(
                          declared_regions[inner].offset));
      }
    }
  }

  if (!validate_relocations(reader, reloc_regions, symbol_count, image_size,
                            report)) {
    return report;
  }

  report = VerificationReport{};
  report.format = Format::Xcoff64;
  report.endianness = Endianness::Big;
  report.machine = Machine::PowerPc;
  report.image_size = image_size;
  report.section_count = section_count;
  report.symbol_count = symbol_count;
  report.detail = "ok";
  return report;
}
}  // namespace objverify::detail
