#include <cstdint>
#include <vector>

#include "bounded_reader.hpp"
#include "format_layouts.hpp"
#include "verifier_common.hpp"

namespace objverify::detail {
namespace {

using Verification = VerificationReport;

struct EcoffIdentity {
  Endianness endianness = Endianness::Unknown;
  Machine machine = Machine::Unknown;
};

Verification reject(Status status, std::size_t image_size,
                    Endianness endianness, Machine machine,
                    const char* detail,
                    std::size_t offset = static_cast<std::size_t>(-1)) {
  return fail(status, Format::Ecoff, endianness, machine, image_size, detail,
              offset);
}

bool identify_ecoff(std::uint16_t magic, EcoffIdentity& identity) {
  for (const MagicInfo& candidate : kEcoffMagics) {
    if (candidate.magic == magic) {
      identity.endianness = candidate.endianness;
      identity.machine = candidate.machine;
      return true;
    }
  }
  return false;
}

bool check_region(const BoundedReader& reader, const Region& region,
                  Status status, const char* detail,
                  std::size_t image_size, Endianness endianness,
                  Machine machine, Verification& report) {
  std::size_t failing_offset = 0;
  if (!reader.contains(region, &failing_offset)) {
    report = reject(status, image_size, endianness, machine, detail,
                    failing_offset);
    return false;
  }
  return true;
}

// Iterative DFS over the parent (f_rfd) graph.  f_rfd is either the root
// marker or an absolute FDR index; revisiting a gray node proves a cycle and
// is reported rather than followed indefinitely.
bool fdr_graph_is_acyclic(const BoundedReader& reader, std::uint32_t fdr_count,
                          std::uint64_t fdr_offset,
                          std::size_t image_size, Endianness endianness,
                          Machine machine, Verification& report) {
  enum class Color : std::uint8_t { White, Gray, Black };
  std::vector<Color> color(fdr_count, Color::White);

  for (std::uint32_t root = 0; root < fdr_count; ++root) {
    if (color[root] != Color::White) {
      continue;
    }
    std::vector<std::uint32_t> stack;
    stack.push_back(root);
    while (!stack.empty()) {
      const std::uint32_t current = stack.back();
      if (color[current] == Color::White) {
        color[current] = Color::Gray;
      }

      const std::uint64_t fdr_entry =
          fdr_offset +
          static_cast<std::uint64_t>(current) * kEcoffFileDescriptorSize;
      std::uint32_t parent;
      if (!reader.u32(fdr_entry + kEcoffFdrRelativeFd, parent)) {
        report = reject(Status::TableOverflow, image_size, endianness,
                        machine, "FDR parent index crosses image boundary",
                        BoundedReader::saturate(fdr_entry));
        return false;
      }

      if (parent == kEcoffRootFile) {
        color[current] = Color::Black;
        stack.pop_back();
        continue;
      }
      if (parent >= fdr_count) {
        report = reject(Status::BadSymbolReference, image_size, endianness,
                        machine, "FDR parent index is out of range",
                        BoundedReader::saturate(
                            fdr_entry + kEcoffFdrRelativeFd));
        return false;
      }
      if (color[parent] == Color::Gray) {
        report = reject(Status::SymbolTableCycle, image_size, endianness,
                        machine, "FDR parent graph contains a cycle",
                        BoundedReader::saturate(
                            fdr_entry + kEcoffFdrRelativeFd));
        return false;
      }
      if (color[parent] == Color::Black) {
        color[current] = Color::Black;
        stack.pop_back();
        continue;
      }
      stack.push_back(parent);
    }
  }
  return true;
}

}  // namespace

VerificationReport verify_ecoff(
    std::span<const std::uint8_t> image) noexcept {
  const std::size_t image_size = image.size();
  if (image_size < kEcoffFileHeaderSize) {
    return reject(Status::Truncated, image_size, Endianness::Unknown,
                  Machine::Unknown,
                  "image shorter than ECOFF file header");
  }

  // Magic determines byte order, so decode it both ways until identified.
  BoundedReader probe(image, Endianness::Little);
  std::uint16_t magic;
  if (!probe.u16(kEcoffFhMagic, magic)) {
    return reject(Status::Truncated, image_size, Endianness::Unknown,
                  Machine::Unknown, "magic field crosses image boundary");
  }
  EcoffIdentity identity;
  if (!identify_ecoff(magic, identity)) {
    return reject(Status::BadMagic, image_size, Endianness::Unknown,
                  Machine::Unknown, "unsupported ECOFF magic");
  }

  BoundedReader reader(image, identity.endianness);
  std::uint16_t section_count;
  std::uint16_t optional_header_size;
  std::uint32_t f_symptr;
  std::uint32_t f_nsyms;
  if (!reader.u16(kEcoffFhSectionCount, section_count) ||
      !reader.u16(kEcoffFhOptionalHeaderSize, optional_header_size) ||
      !reader.u32(kEcoffFhSymbolPtr, f_symptr) ||
      !reader.u32(kEcoffFhSymbolCount, f_nsyms)) {
    return reject(Status::Truncated, image_size, identity.endianness,
                  identity.machine, "file header field crosses boundary");
  }

  // Optional header sits between the fixed header and the section table and
  // must not reach into (or past) the section table origin.
  const std::uint64_t section_table_offset =
      kEcoffFileHeaderSize + optional_header_size;
  if (section_table_offset > image_size) {
    return reject(Status::HeaderOverflow, image_size, identity.endianness,
                  identity.machine,
                  "optional header reaches past end of image",
                  kEcoffFileHeaderSize);
  }

  std::vector<Region> declared_regions;
  std::vector<Region> reloc_regions;
  declared_regions.push_back(Region{0, kEcoffFileHeaderSize});
  if (optional_header_size != 0) {
    declared_regions.push_back(
        Region{kEcoffFileHeaderSize, optional_header_size});
  }

  const auto section_table = make_region(section_table_offset, section_count,
                                         kEcoffSectionHeaderSize);
  if (!section_table.has_value()) {
    return reject(Status::TableOverflow, image_size, identity.endianness,
                  identity.machine,
                  "section table size multiplication overflows");
  }
  Verification report;
  if (!check_region(reader, *section_table, Status::TableOverflow,
                    "section header table extends past end of image",
                    image_size, identity.endianness, identity.machine,
                    report)) {
    return report;
  }
  declared_regions.push_back(*section_table);

  for (std::uint16_t index = 0; index < section_count; ++index) {
    const std::uint64_t header =
        section_table_offset +
        static_cast<std::uint64_t>(index) * kEcoffSectionHeaderSize;
    std::uint32_t data_size;
    std::uint32_t data_ptr;
    std::uint32_t reloc_ptr;
    std::uint32_t reloc_count;
    std::uint32_t line_ptr;
    std::uint32_t line_count;
    if (!reader.u32(header + kEcoffShSize, data_size) ||
        !reader.u32(header + kEcoffShDataPtr, data_ptr) ||
        !reader.u32(header + kEcoffShRelocPtr, reloc_ptr) ||
        !reader.u32(header + kEcoffShRelocCount, reloc_count) ||
        !reader.u32(header + kEcoffShLinePtr, line_ptr) ||
        !reader.u32(header + kEcoffShLineCount, line_count)) {
      return reject(Status::TableOverflow, image_size, identity.endianness,
                    identity.machine,
                    "section header field crosses image boundary",
                    BoundedReader::saturate(header));
    }

    const auto data_region = make_region(data_ptr, data_size, 1);
    const auto reloc_region =
        make_region(reloc_ptr, reloc_count, kEcoffRelocEntrySize);
    const auto line_region =
        make_region(line_ptr, line_count, kEcoffLineEntrySize);
    if (!data_region.has_value() || !reloc_region.has_value() ||
        !line_region.has_value()) {
      return reject(Status::TableOverflow, image_size, identity.endianness,
                    identity.machine,
                    "section table size multiplication overflows",
                    BoundedReader::saturate(header));
    }
    if (!check_region(reader, *data_region, Status::Truncated,
                      "section data region is truncated", image_size,
                      identity.endianness, identity.machine, report) ||
        !check_region(reader, *reloc_region, Status::Truncated,
                      "relocation region is truncated", image_size,
                      identity.endianness, identity.machine, report) ||
        !check_region(reader, *line_region, Status::Truncated,
                      "line number region is truncated", image_size,
                      identity.endianness, identity.machine, report)) {
      return report;
    }
    reloc_regions.push_back(*reloc_region);
    declared_regions.push_back(*data_region);
    declared_regions.push_back(*reloc_region);
    declared_regions.push_back(*line_region);
  }

  // Symbolic header (HDRR) at f_symptr.  f_nsyms is the legacy count of
  // local SYMR records and must describe a bounded region as well.
  const Region symbolic_header{f_symptr, kEcoffSymbolicHeaderSize};
  if (!check_region(reader, symbolic_header, Status::TableOverflow,
                    "symbolic header crosses image boundary", image_size,
                    identity.endianness, identity.machine, report)) {
    return report;
  }
  declared_regions.push_back(symbolic_header);

  const auto legacy_symbols =
      make_region(f_symptr, f_nsyms, kEcoffLocalSymbolSize);
  if (!legacy_symbols.has_value()) {
    return reject(Status::TableOverflow, image_size, identity.endianness,
                  identity.machine, "f_nsyms multiplication overflows");
  }
  if (!check_region(reader, *legacy_symbols, Status::TableOverflow,
                    "f_nsyms region extends past end of image", image_size,
                    identity.endianness, identity.machine, report)) {
    return report;
  }

  std::uint32_t local_max;
  std::uint32_t opt_max;
  std::uint32_t aux_max;
  std::uint32_t fdr_max;
  std::uint32_t ext_max;
  std::uint32_t pdr_max;
  std::uint32_t line_count;
  std::uint32_t string_size;
  std::uint32_t string_base;
  if (!reader.u32(f_symptr + kEcoffHdrMaxLocalSymbol, local_max) ||
      !reader.u32(f_symptr + kEcoffHdrMaxOptimization, opt_max) ||
      !reader.u32(f_symptr + kEcoffHdrMaxAuxiliary, aux_max) ||
      !reader.u32(f_symptr + kEcoffHdrMaxFileDescriptor, fdr_max) ||
      !reader.u32(f_symptr + kEcoffHdrMaxExternal, ext_max) ||
      !reader.u32(f_symptr + kEcoffHdrMaxProcedure, pdr_max) ||
      !reader.u32(f_symptr + kEcoffHdrLineCount, line_count) ||
      !reader.u32(f_symptr + kEcoffHdrStringSize, string_size) ||
      !reader.u32(f_symptr + kEcoffHdrStringBase, string_base)) {
    return reject(Status::TableOverflow, image_size, identity.endianness,
                  identity.machine,
                  "symbolic header count field crosses boundary");
  }

  std::uint32_t local_offset;
  std::uint32_t opt_offset;
  std::uint32_t aux_offset;
  std::uint32_t fdr_offset;
  std::uint32_t ext_offset;
  std::uint32_t pdr_offset;
  std::uint32_t line_offset;
  if (!reader.u32(f_symptr + kEcoffHdrLocalOffset, local_offset) ||
      !reader.u32(f_symptr + kEcoffHdrOptimizationOffset, opt_offset) ||
      !reader.u32(f_symptr + kEcoffHdrAuxiliaryOffset, aux_offset) ||
      !reader.u32(f_symptr + kEcoffHdrFileDescriptorOffset, fdr_offset) ||
      !reader.u32(f_symptr + kEcoffHdrExternalOffset, ext_offset) ||
      !reader.u32(f_symptr + kEcoffHdrProcedureOffset, pdr_offset) ||
      !reader.u32(f_symptr + kEcoffHdrLineOffset, line_offset)) {
    return reject(Status::TableOverflow, image_size, identity.endianness,
                  identity.machine,
                  "symbolic table offset field crosses boundary");
  }
  const auto local_region =
      make_region(local_offset, local_max, kEcoffLocalSymbolSize);
  const auto opt_region =
      make_region(opt_offset, opt_max, kEcoffOptimizationEntrySize);
  const auto aux_region =
      make_region(aux_offset, aux_max, kEcoffAuxEntrySize);
  const auto fdr_region =
      make_region(fdr_offset, fdr_max, kEcoffFileDescriptorSize);
  const auto ext_region =
      make_region(ext_offset, ext_max, kEcoffExternalSymbolSize);
  const auto pdr_region =
      make_region(pdr_offset, pdr_max, kEcoffProcedureDescriptorSize);
  const auto line_region =
      make_region(line_offset, line_count, kEcoffLineEntrySize);
  if (!local_region || !opt_region || !aux_region || !fdr_region ||
      !ext_region || !pdr_region || !line_region) {
    return reject(Status::TableOverflow, image_size, identity.endianness,
                  identity.machine,
                  "symbolic sub-table size multiplication overflows");
  }

  struct NamedRegion {
    Region region;
    const char* detail;
  };
  const NamedRegion sub_tables[] = {
      {*local_region, "local symbol table extends past end of image"},
      {*opt_region, "optimization table extends past end of image"},
      {*aux_region, "auxiliary symbol table extends past end of image"},
      {*fdr_region, "file descriptor table extends past end of image"},
      {*ext_region, "external symbol table extends past end of image"},
      {*pdr_region, "procedure descriptor table extends past end of image"},
      {*line_region, "line number table extends past end of image"},
  };
  for (const NamedRegion& table : sub_tables) {
    if (!check_region(reader, table.region, Status::Truncated, table.detail,
                      image_size, identity.endianness, identity.machine,
                      report)) {
      return report;
    }
    declared_regions.push_back(table.region);
  }

  // String space: issBase gives the absolute start and cbSs its size.  It
  // must be fully contained and terminate with a NUL byte.
  if (string_size != 0) {
    const Region string_region{string_base, string_size};
    if (!check_region(reader, string_region, Status::BadStringTable,
                      "string space extends past end of image", image_size,
                      identity.endianness, identity.machine, report)) {
      return report;
    }
    std::uint8_t last_byte;
    if (!reader.byte_at(string_region.end() - 1, last_byte)) {
      return reject(Status::BadStringTable, image_size, identity.endianness,
                    identity.machine,
                    "string space terminator byte unreadable");
    }
    if (last_byte != 0) {
      return reject(Status::UnterminatedString, image_size,
                    identity.endianness, identity.machine,
                    "string space lacks trailing NUL terminator",
                    BoundedReader::saturate(string_region.end() - 1));
    }
    declared_regions.push_back(string_region);
  }

  // Pairwise overlap detection across every declared region.  A forged image
  // that aliases section data with a relocation table is rejected here.
  for (std::size_t outer = 0; outer < declared_regions.size(); ++outer) {
    for (std::size_t inner = outer + 1; inner < declared_regions.size();
         ++inner) {
      if (overlaps(declared_regions[outer], declared_regions[inner])) {
        return reject(Status::OverlappingRegions, image_size,
                      identity.endianness, identity.machine,
                      "declared object regions overlap",
                      BoundedReader::saturate(declared_regions[inner].offset));
      }
    }
  }

  // FDR parent graph: out-of-range parents and cycles.
  if (fdr_max != 0 &&
      !fdr_graph_is_acyclic(reader, fdr_max, fdr_offset, image_size,
                            identity.endianness, identity.machine, report)) {
    return report;
  }

  // FDR string-space indices must name a NUL-terminated string inside the
  // declared string space.
  if (string_size != 0) {
    const Region string_region{string_base, string_size};
    for (std::uint32_t index = 0; index < fdr_max; ++index) {
      const std::uint64_t fdr_entry =
          fdr_offset +
          static_cast<std::uint64_t>(index) * kEcoffFileDescriptorSize;
      std::uint32_t string_index;
      if (!reader.u32(fdr_entry + kEcoffFdrStringIndex, string_index)) {
        return reject(Status::TableOverflow, image_size, identity.endianness,
                      identity.machine, "FDR string index crosses boundary",
                      BoundedReader::saturate(fdr_entry));
      }
      if (string_index >= string_size) {
        return reject(Status::BadSymbolReference, image_size,
                      identity.endianness, identity.machine,
                      "FDR string index is out of range",
                      BoundedReader::saturate(
                          fdr_entry + kEcoffFdrStringIndex));
      }
      std::size_t failing_offset = 0;
      if (!reader.has_nul_terminator(string_region,
                                     string_base + string_index,
                                     &failing_offset)) {
        return reject(Status::UnterminatedString, image_size,
                      identity.endianness, identity.machine,
                      "FDR string is not NUL-terminated", failing_offset);
      }
    }

    // Local and external symbol name indices.
    const auto check_symbol_names = [&](std::uint64_t table_offset,
                                        std::uint32_t count,
                                        std::uint64_t record_size,
                                        const char* label) {
      for (std::uint32_t index = 0; index < count; ++index) {
        const std::uint64_t entry =
            table_offset + static_cast<std::uint64_t>(index) * record_size;
        std::uint32_t string_index;
        if (!reader.u32(entry + kEcoffSymStringIndex, string_index)) {
          report = reject(Status::TableOverflow, image_size,
                          identity.endianness, identity.machine, label,
                          BoundedReader::saturate(entry));
          return false;
        }
        if (string_index >= string_size) {
          report = reject(Status::BadSymbolReference, image_size,
                          identity.endianness, identity.machine,
                          "symbol string index is out of range",
                          BoundedReader::saturate(
                              entry + kEcoffSymStringIndex));
          return false;
        }
        std::size_t failing_offset = 0;
        if (!reader.has_nul_terminator(string_region,
                                       string_base + string_index,
                                       &failing_offset)) {
          report = reject(Status::UnterminatedString, image_size,
                          identity.endianness, identity.machine,
                          "symbol string is not NUL-terminated",
                          failing_offset);
          return false;
        }
      }
      return true;
    };
    if (!check_symbol_names(local_offset, local_max, kEcoffLocalSymbolSize,
                            "local symbol entry crosses boundary") ||
        !check_symbol_names(ext_offset, ext_max, kEcoffExternalSymbolSize,
                            "external symbol entry crosses boundary")) {
      return report;
    }
  }

  // Relocation closure.  The high bit selects external vs local symbols;
  // every reference must name an existing record of the right class.
  for (const Region& region : reloc_regions) {
    if (region.size == 0) {
      continue;
    }
    const std::uint64_t entries = region.size / kEcoffRelocEntrySize;
    for (std::uint64_t index = 0; index < entries; ++index) {
      const std::uint64_t entry =
          region.offset + index * kEcoffRelocEntrySize;
      std::int32_t raw_index;
      if (!reader.i32(entry + kEcoffRelSymbolIndex, raw_index)) {
        return reject(Status::BadRelocation, image_size,
                      identity.endianness, identity.machine,
                      "relocation symbol index crosses boundary",
                      BoundedReader::saturate(entry));
      }
      if (raw_index < 0) {
        const std::uint32_t external_index =
            static_cast<std::uint32_t>(-1 - raw_index);
        if (external_index >= ext_max) {
          return reject(Status::UnresolvedRelocation, image_size,
                        identity.endianness, identity.machine,
                        "relocation references missing external symbol",
                        BoundedReader::saturate(
                            entry + kEcoffRelSymbolIndex));
        }
      } else if (static_cast<std::uint32_t>(raw_index) >= local_max) {
        return reject(Status::UnresolvedRelocation, image_size,
                      identity.endianness, identity.machine,
                      "relocation references missing local symbol",
                      BoundedReader::saturate(
                          entry + kEcoffRelSymbolIndex));
      }
    }
  }

  report = VerificationReport{};
  report.format = Format::Ecoff;
  report.endianness = identity.endianness;
  report.machine = identity.machine;
  report.image_size = image_size;
  report.section_count = section_count;
  report.symbol_count = local_max + ext_max;
  report.detail = "ok";
  return report;
}
}  // namespace objverify::detail
