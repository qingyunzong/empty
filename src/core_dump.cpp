#include "core_dump/core_dump.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

namespace coredump {
namespace {

constexpr std::size_t kElfHeaderSize = 64;
constexpr std::size_t kProgramHeaderSize = 56;
constexpr std::size_t kNoteHeaderSize = 12;
constexpr std::size_t kPrstatusRegistersOffset = 112;
constexpr std::size_t kX86_64RegisterCount = 27;
constexpr std::size_t kPrstatusMinimumSize =
    kPrstatusRegistersOffset + kX86_64RegisterCount * 8;  // 328

std::uint16_t read_le16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(p[0]) |
      static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t read_le32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) |
         (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) |
         (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t read_le64(const std::uint8_t* p) {
  return static_cast<std::uint64_t>(p[0]) |
         (static_cast<std::uint64_t>(p[1]) << 8) |
         (static_cast<std::uint64_t>(p[2]) << 16) |
         (static_cast<std::uint64_t>(p[3]) << 24) |
         (static_cast<std::uint64_t>(p[4]) << 32) |
         (static_cast<std::uint64_t>(p[5]) << 40) |
         (static_cast<std::uint64_t>(p[6]) << 48) |
         (static_cast<std::uint64_t>(p[7]) << 56);
}

std::string hex_string(const std::uint8_t* data, std::size_t size) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(kHex[data[i] >> 4]);
    out.push_back(kHex[data[i] & 0x0f]);
  }
  return out;
}

std::size_t checked_range(ByteView view, std::uint64_t offset,
                          std::uint64_t length, ErrorCode code,
                          const char* what) {
  if (offset > view.size || length > view.size - offset) {
    throw ParseError(code, std::string(what) + " is outside the ELF image");
  }
  return static_cast<std::size_t>(offset + length);
}

std::size_t align4(std::size_t value, ErrorCode code, const char* what) {
  if (value > std::numeric_limits<std::size_t>::max() - 3) {
    throw ParseError(code, std::string(what) + " alignment overflows");
  }
  return (value + 3) & ~static_cast<std::size_t>(3);
}

std::vector<NoteRecord> decode_note_range(ByteView image, std::uint64_t offset,
                                          std::uint64_t size) {
  const std::size_t end =
      checked_range(image, offset, size, ErrorCode::BadNote, "PT_NOTE segment");
  std::size_t cursor = static_cast<std::size_t>(offset);
  std::vector<NoteRecord> result;

  while (cursor < end) {
    if (end - cursor < kNoteHeaderSize) {
      throw ParseError(ErrorCode::TruncatedNote,
                       "PT_NOTE has a trailing fragment smaller than a note "
                       "header at offset " +
                           std::to_string(cursor));
    }
    const std::uint32_t name_size = read_le32(image.data + cursor);
    const std::uint32_t desc_size = read_le32(image.data + cursor + 4);
    const std::uint32_t type = read_le32(image.data + cursor + 8);

    if (name_size == 0) {
      throw ParseError(ErrorCode::BadNote,
                       "note at offset " + std::to_string(cursor) +
                           " has an empty name");
    }

    const std::size_t name_offset = cursor + kNoteHeaderSize;
    if (name_size > end - name_offset) {
      throw ParseError(ErrorCode::TruncatedNote,
                       "note name at offset " + std::to_string(cursor) +
                           " is truncated");
    }
    const std::size_t name_end = name_offset + name_size;
    const std::size_t desc_offset =
        align4(name_end, ErrorCode::TruncatedNote, "note name");
    if (desc_offset > end) {
      throw ParseError(ErrorCode::TruncatedNote,
                       "note name padding at offset " +
                           std::to_string(cursor) + " exceeds PT_NOTE");
    }
    if (desc_size > end - desc_offset) {
      throw ParseError(ErrorCode::TruncatedNote,
                       "note descriptor at offset " +
                           std::to_string(desc_offset) + " is truncated");
    }
    const std::size_t desc_end = desc_offset + desc_size;
    const std::size_t next =
        align4(desc_end, ErrorCode::TruncatedNote, "note descriptor");

    NoteRecord note;
    note.name_size = name_size;
    note.type = type;
    note.desc_offset = desc_offset;
    note.desc = ByteView(image.data + desc_offset, desc_size);

    std::string raw_name(reinterpret_cast<const char*>(image.data + name_offset),
                         name_size);
    const std::size_t nul = raw_name.find('\0');
    if (nul != std::string::npos) {
      raw_name.resize(nul);
    }
    note.name = std::move(raw_name);
    result.push_back(std::move(note));

    // A complete final descriptor may end at the segment boundary without
    // trailing alignment padding.  Anything shorter than its declared descsz
    // was already rejected above.
    cursor = next > end ? end : next;
  }

  return result;
}

}  // namespace

ParseError::ParseError(ErrorCode code, const std::string& message)
    : std::runtime_error(message), code_(code) {}

// ---------------------------------------------------------------------------
// FileMappingTable
// ---------------------------------------------------------------------------
const FileMapping* FileMappingTable::find(std::uint64_t va) const noexcept {
  const auto it = std::upper_bound(
      entries.begin(), entries.end(), va,
      [](std::uint64_t value, const FileMapping& mapping) {
        return value < mapping.start;
      });
  if (it == entries.begin()) {
    return nullptr;
  }
  auto cursor = it;
  while (cursor != entries.begin()) {
    --cursor;
    const FileMapping& candidate = *cursor;
    if (candidate.end <= candidate.start) {
      continue;  // zero-length entry can never cover an address
    }
    if (va >= candidate.start && va < candidate.end) {
      return &candidate;
    }
    if (candidate.start <= va) {
      // Entries are non-overlapping and sorted, so no earlier entry can cover
      // an address past this candidate's end.
      return nullptr;
    }
  }
  return nullptr;
}

// ---------------------------------------------------------------------------
// AuxiliaryVector
// ---------------------------------------------------------------------------
std::optional<std::uint64_t> AuxiliaryVector::get(
    std::uint64_t type) const noexcept {
  for (const AuxvEntry& entry : entries) {
    if (entry.type == type) {
      return entry.value;
    }
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// SymbolIndex
// ---------------------------------------------------------------------------
std::string SymbolIndex::normalize_build_id(const std::string& build_id) {
  std::size_t first = 0;
  std::size_t last = build_id.size();
  while (first < last &&
         (build_id[first] == ' ' || build_id[first] == '\t' ||
          build_id[first] == '\n' || build_id[first] == '\r')) {
    ++first;
  }
  while (last > first &&
         (build_id[last - 1] == ' ' || build_id[last - 1] == '\t' ||
          build_id[last - 1] == '\n' || build_id[last - 1] == '\r')) {
    --last;
  }
  if (last - first >= 2 && build_id[first] == '0' &&
      (build_id[first + 1] == 'x' || build_id[first + 1] == 'X')) {
    first += 2;
  }

  std::string normalized;
  normalized.reserve(last - first);
  for (std::size_t i = first; i < last; ++i) {
    char c = build_id[i];
    if (c >= 'A' && c <= 'F') {
      c = static_cast<char>(c - 'A' + 'a');
    }
    const bool is_digit = c >= '0' && c <= '9';
    const bool is_hex_letter = c >= 'a' && c <= 'f';
    if (!is_digit && !is_hex_letter) {
      throw ParseError(ErrorCode::InvalidSymbolIndex,
                       "build-id contains a non-hexadecimal character");
    }
    normalized.push_back(c);
  }
  if (normalized.empty()) {
    throw ParseError(ErrorCode::InvalidSymbolIndex, "build-id is empty");
  }
  return normalized;
}

void SymbolIndex::add_module(const std::string& build_id,
                             std::vector<Symbol> symbols) {
  if (symbols.empty()) {
    throw ParseError(ErrorCode::InvalidSymbolIndex,
                     "symbol set must contain at least one symbol");
  }
  const std::string key = normalize_build_id(build_id);
  std::stable_sort(symbols.begin(), symbols.end(),
                   [](const Symbol& lhs, const Symbol& rhs) {
                     return lhs.address < rhs.address;
                   });
  modules_[key] = std::move(symbols);
}

bool SymbolIndex::has(const std::string& build_id) const {
  const std::string key = normalize_build_id(build_id);
  return modules_.find(key) != modules_.end();
}

std::size_t SymbolIndex::symbol_count(const std::string& build_id) const {
  const std::string key = normalize_build_id(build_id);
  const auto it = modules_.find(key);
  return it == modules_.end() ? 0 : it->second.size();
}

const std::vector<Symbol>* SymbolIndex::symbols_for(
    const std::string& build_id) const {
  const std::string key = normalize_build_id(build_id);
  const auto it = modules_.find(key);
  return it == modules_.end() ? nullptr : &it->second;
}

std::optional<SymbolHit> SymbolIndex::find(
    const std::string& build_id, std::uint64_t module_offset) const {
  const std::string key = normalize_build_id(build_id);
  const auto module = modules_.find(key);
  if (module == modules_.end() || module->second.empty()) {
    return std::nullopt;
  }
  const std::vector<Symbol>& symbols = module->second;
  const auto it = std::upper_bound(
      symbols.begin(), symbols.end(), module_offset,
      [](std::uint64_t value, const Symbol& symbol) {
        return value < symbol.address;
      });
  if (it == symbols.begin()) {
    return std::nullopt;
  }
  const Symbol& symbol = *(it - 1);
  SymbolHit hit;
  hit.symbol = &symbol;
  hit.offset = module_offset - symbol.address;
  hit.within_size =
      symbol.size == 0 ? hit.offset == 0 : hit.offset < symbol.size;
  return hit;
}

// ---------------------------------------------------------------------------
// CoreDump construction and validation
// ---------------------------------------------------------------------------
CoreDump::CoreDump(ByteView image) : image_(image) { parse(); }

void CoreDump::parse() {
  if (image_.data == nullptr || image_.size < kElfHeaderSize) {
    throw ParseError(ErrorCode::Truncated,
                     "ELF image is smaller than a 64-bit ELF header");
  }

  const std::uint8_t* ident = image_.data;
  if (!(ident[0] == 0x7f && ident[1] == 'E' && ident[2] == 'L' &&
        ident[3] == 'F')) {
    throw ParseError(ErrorCode::BadMagic, "ELF magic is missing");
  }
  if (ident[4] != 2) {
    throw ParseError(ErrorCode::UnsupportedClass,
                     "only ELFCLASS64 core images are supported");
  }
  if (ident[5] != 1) {
    throw ParseError(ErrorCode::UnsupportedEndianness,
                     "only little-endian core images are supported");
  }
  if (ident[6] != 1) {
    throw ParseError(ErrorCode::UnsupportedVersion,
                     "only ELF version 1 is supported");
  }

  header_.type = read_le16(image_.data + 16);
  header_.machine = read_le16(image_.data + 18);
  header_.version = read_le32(image_.data + 20);
  header_.entry = read_le64(image_.data + 24);
  header_.phoff = read_le64(image_.data + 32);
  header_.shoff = read_le64(image_.data + 40);
  header_.flags = read_le32(image_.data + 48);
  header_.ehsize = read_le16(image_.data + 52);
  header_.phentsize = read_le16(image_.data + 54);
  header_.phnum = read_le16(image_.data + 56);
  header_.shentsize = read_le16(image_.data + 58);
  header_.shnum = read_le16(image_.data + 60);
  header_.shstrndx = read_le16(image_.data + 62);

  if (header_.type != elf::ET_CORE) {
    throw ParseError(ErrorCode::UnsupportedType,
                     "ELF e_type is not ET_CORE");
  }
  if (header_.machine != elf::EM_X86_64) {
    throw ParseError(ErrorCode::UnsupportedMachine,
                     "core image is not an x86-64 image");
  }
  if (header_.version != 1) {
    throw ParseError(ErrorCode::UnsupportedVersion,
                     "ELF e_version is not 1");
  }
  if (header_.ehsize != kElfHeaderSize) {
    throw ParseError(ErrorCode::BadElfHeader,
                     "ELF e_ehsize is not 64 bytes");
  }
  if (header_.phentsize != kProgramHeaderSize) {
    throw ParseError(ErrorCode::BadElfHeader,
                     "ELF e_phentsize is not 56 bytes");
  }
  if (header_.phnum == 0) {
    throw ParseError(ErrorCode::BadElfHeader,
                     "ELF core image has no program headers");
  }
  if (header_.phoff < kElfHeaderSize) {
    throw ParseError(ErrorCode::BadElfHeader,
                     "ELF program header table overlaps the ELF header");
  }

  parse_program_headers();
  sort_load_segments();
  parse_notes();
  parse_threads();
  parse_file_mappings();
  parse_auxv();
}

void CoreDump::parse_program_headers() {
  const std::uint64_t table_size =
      static_cast<std::uint64_t>(header_.phnum) * kProgramHeaderSize;
  const std::size_t table_end =
      checked_range(image_, header_.phoff, table_size,
                    ErrorCode::BadProgramHeader, "program header table");
  (void)table_end;

  const std::uint8_t* base =
      image_.data + static_cast<std::size_t>(header_.phoff);
  program_headers_.reserve(header_.phnum);

  std::size_t note_segments = 0;
  std::size_t load_segments = 0;

  for (std::uint16_t i = 0; i < header_.phnum; ++i) {
    const std::uint8_t* raw = base + static_cast<std::size_t>(i) * kProgramHeaderSize;
    ProgramHeader ph;
    ph.type = read_le32(raw);
    ph.flags = read_le32(raw + 4);
    ph.offset = read_le64(raw + 8);
    ph.vaddr = read_le64(raw + 16);
    ph.paddr = read_le64(raw + 24);
    ph.filesz = read_le64(raw + 32);
    ph.memsz = read_le64(raw + 40);
    ph.align = read_le64(raw + 48);

    checked_range(image_, ph.offset, ph.filesz, ErrorCode::OutOfBounds,
                  "program header segment");

    if (ph.type == elf::PT_LOAD) {
      if (ph.memsz < ph.filesz) {
        throw ParseError(ErrorCode::BadProgramHeader,
                         "PT_LOAD segment " + std::to_string(i) +
                             " has p_memsz < p_filesz");
      }
      if (ph.filesz > 0) {
        ++load_segments;
      }
    } else if (ph.type == elf::PT_NOTE) {
      if (ph.filesz > 0) {
        ++note_segments;
      }
    }
    program_headers_.push_back(ph);
  }

  if (note_segments == 0) {
    throw ParseError(ErrorCode::BadProgramHeader,
                     "ELF core image has no non-empty PT_NOTE segment");
  }
  if (load_segments == 0) {
    throw ParseError(ErrorCode::BadProgramHeader,
                     "ELF core image has no non-empty PT_LOAD segment");
  }
}

void CoreDump::sort_load_segments() {
  for (const ProgramHeader& ph : program_headers_) {
    if (ph.type == elf::PT_LOAD && ph.filesz > 0) {
      loads_.push_back(ph);
    }
  }
  std::stable_sort(loads_.begin(), loads_.end(),
                   [](const ProgramHeader& lhs, const ProgramHeader& rhs) {
                     return lhs.vaddr < rhs.vaddr;
                   });
}

void CoreDump::parse_notes() {
  for (const ProgramHeader& ph : program_headers_) {
    if (ph.type != elf::PT_NOTE || ph.filesz == 0) {
      continue;
    }
    std::vector<NoteRecord> segment_notes =
        decode_note_range(image_, ph.offset, ph.filesz);
    notes_.insert(notes_.end(), segment_notes.begin(), segment_notes.end());
  }
}

void CoreDump::parse_threads() {
  for (const NoteRecord& note : notes_) {
    if (note.type != elf::NT_PRSTATUS) {
      continue;
    }
    if (note.desc.size < kPrstatusMinimumSize) {
      throw ParseError(ErrorCode::BadThreadStatus,
                       "NT_PRSTATUS descriptor at offset " +
                           std::to_string(note.desc_offset) +
                           " is too small for x86-64 registers");
    }
    const std::uint8_t* d = note.desc.data;
    ThreadContext thread;
    thread.signal = static_cast<std::int32_t>(read_le32(d));
    thread.code = static_cast<std::int32_t>(read_le32(d + 4));
    thread.errno_value = static_cast<std::int32_t>(read_le32(d + 8));
    thread.cursig = static_cast<std::int16_t>(read_le16(d + 12));
    thread.tid = read_le32(d + 32);

    const std::uint8_t* r = d + kPrstatusRegistersOffset;
    const auto reg = [r](std::size_t index) {
      return read_le64(r + index * 8);
    };
    thread.regs.r15 = reg(0);
    thread.regs.r14 = reg(1);
    thread.regs.r13 = reg(2);
    thread.regs.r12 = reg(3);
    thread.regs.rbp = reg(4);
    thread.regs.rbx = reg(5);
    thread.regs.r11 = reg(6);
    thread.regs.r10 = reg(7);
    thread.regs.r9 = reg(8);
    thread.regs.r8 = reg(9);
    thread.regs.rax = reg(10);
    thread.regs.rcx = reg(11);
    thread.regs.rdx = reg(12);
    thread.regs.rsi = reg(13);
    thread.regs.rdi = reg(14);
    thread.regs.orig_rax = reg(15);
    thread.regs.rip = reg(16);
    thread.regs.cs = reg(17);
    thread.regs.eflags = reg(18);
    thread.regs.rsp = reg(19);
    thread.regs.ss = reg(20);
    thread.regs.fs_base = reg(21);
    thread.regs.gs_base = reg(22);
    thread.regs.ds = reg(23);
    thread.regs.es = reg(24);
    thread.regs.fs = reg(25);
    thread.regs.gs = reg(26);

    threads_.push_back(thread);
  }
}

void CoreDump::parse_file_mappings() {
  const NoteRecord* file_note = nullptr;
  for (const NoteRecord& note : notes_) {
    if (note.type == elf::NT_FILE) {
      file_note = &note;
      break;
    }
  }
  if (file_note == nullptr) {
    return;
  }

  ByteView desc = file_note->desc;
  if (desc.size < 16) {
    throw ParseError(ErrorCode::BadFileNote,
                     "NT_FILE descriptor is smaller than its header");
  }

  const std::uint64_t count = read_le64(desc.data);
  const std::uint64_t page_size = read_le64(desc.data + 8);
  const std::size_t header_bytes = 16;
  const std::size_t entry_bytes = 24;
  if (count > (desc.size - header_bytes) / entry_bytes) {
    throw ParseError(ErrorCode::BadFileNote,
                     "NT_FILE declares " + std::to_string(count) +
                         " mappings but its descriptor is truncated");
  }

  std::vector<FileMapping> parsed;
  parsed.reserve(static_cast<std::size_t>(count));
  const std::size_t entries_end =
      header_bytes + static_cast<std::size_t>(count) * entry_bytes;

  for (std::uint64_t i = 0; i < count; ++i) {
    const std::uint8_t* e =
        desc.data + header_bytes + static_cast<std::size_t>(i) * entry_bytes;
    FileMapping mapping;
    mapping.start = read_le64(e);
    mapping.end = read_le64(e + 8);
    mapping.file_offset = read_le64(e + 16);
    if (mapping.start > mapping.end) {
      throw ParseError(ErrorCode::BadFileNote,
                       "NT_FILE mapping " + std::to_string(i) +
                           " has start greater than end");
    }
    parsed.push_back(std::move(mapping));
  }

  std::size_t cursor = entries_end;
  for (std::uint64_t i = 0; i < count; ++i) {
    std::size_t nul = cursor;
    while (nul < desc.size && desc.data[nul] != 0) {
      ++nul;
    }
    if (nul == desc.size) {
      throw ParseError(ErrorCode::BadFileNote,
                       "NT_FILE path list is truncated at mapping " +
                           std::to_string(i));
    }
    parsed[static_cast<std::size_t>(i)].path.assign(
        reinterpret_cast<const char*>(desc.data + cursor), nul - cursor);
    cursor = nul + 1;
  }

  std::stable_sort(parsed.begin(), parsed.end(),
                   [](const FileMapping& lhs, const FileMapping& rhs) {
                     return lhs.start < rhs.start;
                   });
  for (std::size_t i = 1; i < parsed.size(); ++i) {
    if (parsed[i].start < parsed[i - 1].end) {
      throw ParseError(ErrorCode::OverlappingMapping,
                       "NT_FILE mappings overlap: [" +
                           std::to_string(parsed[i - 1].start) + ", " +
                           std::to_string(parsed[i - 1].end) + ") and [" +
                           std::to_string(parsed[i].start) + ", " +
                           std::to_string(parsed[i].end) + ")");
    }
  }

  mappings_.page_size = page_size;
  mappings_.entries = std::move(parsed);
}

void CoreDump::parse_auxv() {
  const NoteRecord* auxv_note = nullptr;
  for (const NoteRecord& note : notes_) {
    if (note.type == elf::NT_AUXV) {
      auxv_note = &note;
      break;
    }
  }
  if (auxv_note == nullptr) {
    return;
  }

  ByteView desc = auxv_note->desc;
  std::size_t cursor = 0;
  bool terminated = false;
  while (cursor + 16 <= desc.size) {
    AuxvEntry entry;
    entry.type = read_le64(desc.data + cursor);
    entry.value = read_le64(desc.data + cursor + 8);
    auxv_.entries.push_back(entry);
    cursor += 16;
    if (entry.type == elf::AT_NULL) {
      terminated = true;
      break;
    }
  }
  if (!terminated) {
    throw ParseError(ErrorCode::BadAuxv,
                     "NT_AUXV descriptor has no AT_NULL terminator");
  }

  const auto set = [this](std::optional<std::uint64_t>& field,
                          std::uint64_t type) {
    if (!field.has_value()) {
      field = auxv_.get(type);
    }
  };
  set(auxv_.at_phdr, elf::AT_PHDR);
  set(auxv_.at_phent, elf::AT_PHENT);
  set(auxv_.at_phnum, elf::AT_PHNUM);
  set(auxv_.at_pagesz, elf::AT_PAGESZ);
  set(auxv_.at_base, elf::AT_BASE);
  set(auxv_.at_flags, elf::AT_FLAGS);
  set(auxv_.at_entry, elf::AT_ENTRY);
  set(auxv_.at_uid, elf::AT_UID);
  set(auxv_.at_euid, elf::AT_EUID);
  set(auxv_.at_gid, elf::AT_GID);
  set(auxv_.at_egid, elf::AT_EGID);
  set(auxv_.at_platform, elf::AT_PLATFORM);
  set(auxv_.at_hwcap, elf::AT_HWCAP);
  set(auxv_.at_hwcap2, elf::AT_HWCAP2);
  set(auxv_.at_clktck, elf::AT_CLKTCK);
  set(auxv_.at_secure, elf::AT_SECURE);
  set(auxv_.at_random, elf::AT_RANDOM);
  set(auxv_.at_execfn, elf::AT_EXECFN);
  set(auxv_.at_sysinfo_ehdr, elf::AT_SYSINFO_EHDR);
  set(auxv_.at_minsigstksz, elf::AT_MINSIGSTKSZ);

  has_auxv_ = true;
}

// ---------------------------------------------------------------------------
// Virtual address lookup
// ---------------------------------------------------------------------------
std::optional<CoreDump::CoreLocation> CoreDump::locate_va(
    std::uint64_t va) const noexcept {
  const auto it = std::upper_bound(
      loads_.begin(), loads_.end(), va,
      [](std::uint64_t value, const ProgramHeader& ph) {
        return value < ph.vaddr;
      });
  if (it == loads_.begin()) {
    return std::nullopt;
  }

  const ProgramHeader& ph = *(it - 1);
  if (va < ph.vaddr) {
    return std::nullopt;
  }
  const std::uint64_t delta = va - ph.vaddr;
  if (delta >= ph.filesz) {
    return std::nullopt;
  }
  const std::uint64_t core_offset = ph.offset + delta;
  if (core_offset >= image_.size) {
    return std::nullopt;
  }
  const std::size_t offset = static_cast<std::size_t>(core_offset);
  const std::size_t file_backed =
      static_cast<std::size_t>(ph.filesz - delta);
  const std::size_t image_backed = image_.size - offset;
  CoreLocation location;
  location.offset = offset;
  location.available = std::min(file_backed, image_backed);
  return location;
}

const FileMapping* CoreDump::mapping_for_va(std::uint64_t va) const noexcept {
  return mappings_.find(va);
}

// ---------------------------------------------------------------------------
// Module build-id extraction
// ---------------------------------------------------------------------------
ModuleBuildId CoreDump::build_id_for_mapping(
    const FileMapping& mapping) const {
  ModuleBuildId result;
  result.path = mapping.path;
  result.mapping_start = mapping.start;
  result.mapping_end = mapping.end;

  if (mapping.file_offset > mapping.start) {
    result.status = ModuleStatus::HeaderUnavailable;
    result.detail = "mapping file offset is larger than its virtual start";
    return result;
  }
  result.module_base = mapping.start - mapping.file_offset;

  const std::optional<CoreLocation> header_location =
      locate_va(result.module_base);
  if (!header_location || header_location->available < kElfHeaderSize) {
    result.status = ModuleStatus::HeaderUnavailable;
    result.detail =
        "module ELF header is not backed by a complete core PT_LOAD";
    return result;
  }

  const std::uint8_t* ehdr = image_.data + header_location->offset;
  if (!(ehdr[0] == 0x7f && ehdr[1] == 'E' && ehdr[2] == 'L' &&
        ehdr[3] == 'F')) {
    result.status = ModuleStatus::NotElf;
    result.detail = "module start does not contain an ELF magic";
    return result;
  }
  if (ehdr[4] != 2 || ehdr[5] != 1) {
    result.status = ModuleStatus::Malformed;
    result.detail = "module ELF is not 64-bit little-endian";
    return result;
  }
  const std::uint16_t module_type = read_le16(ehdr + 16);
  const std::uint16_t module_machine = read_le16(ehdr + 18);
  if ((module_type != elf::ET_DYN && module_type != elf::ET_EXEC) ||
      module_machine != elf::EM_X86_64) {
    result.status = ModuleStatus::Malformed;
    result.detail = "module ELF has an unexpected type or machine";
    return result;
  }

  const std::uint64_t module_phoff = read_le64(ehdr + 32);
  const std::uint16_t module_phentsize = read_le16(ehdr + 54);
  const std::uint16_t module_phnum = read_le16(ehdr + 56);
  if (module_phnum == 0) {
    result.status = ModuleStatus::NoBuildId;
    result.detail = "module ELF has no program headers";
    return result;
  }
  if (module_phentsize != kProgramHeaderSize) {
    result.status = ModuleStatus::Malformed;
    result.detail = "module ELF e_phentsize is not 56 bytes";
    return result;
  }
  if (module_phoff < kElfHeaderSize) {
    result.status = ModuleStatus::Malformed;
    result.detail = "module program header table overlaps the ELF header";
    return result;
  }

  if (module_phoff >
      std::numeric_limits<std::uint64_t>::max() - result.module_base) {
    result.status = ModuleStatus::Malformed;
    result.detail = "module program header virtual address overflows";
    return result;
  }
  const std::optional<CoreLocation> table_location =
      locate_va(result.module_base + module_phoff);
  const std::uint64_t table_size =
      static_cast<std::uint64_t>(module_phnum) * kProgramHeaderSize;
  if (!table_location || table_location->available < table_size) {
    result.status = ModuleStatus::HeaderUnavailable;
    result.detail =
        "module program header table is not backed by core PT_LOAD bytes";
    return result;
  }

  const std::size_t table_offset = table_location->offset;
  bool saw_note_segment = false;
  bool note_segment_incomplete = false;
  for (std::uint16_t i = 0; i < module_phnum; ++i) {
    const std::size_t raw_offset =
        table_offset + static_cast<std::size_t>(i) * kProgramHeaderSize;
    const std::uint8_t* raw = image_.data + raw_offset;
    const std::uint32_t type = read_le32(raw);
    if (type != elf::PT_NOTE) {
      continue;
    }
    const std::uint64_t note_file_offset = read_le64(raw + 8);
    const std::uint64_t note_size = read_le64(raw + 32);
    if (note_size == 0) {
      continue;
    }
    saw_note_segment = true;
    if (note_file_offset >
        std::numeric_limits<std::uint64_t>::max() - result.module_base) {
      note_segment_incomplete = true;
      continue;
    }
    const std::optional<CoreLocation> note_location =
        locate_va(result.module_base + note_file_offset);
    if (!note_location || note_location->available < note_size) {
      note_segment_incomplete = true;
      continue;
    }

    std::vector<NoteRecord> module_notes;
    try {
      module_notes = decode_note_range(
          image_, static_cast<std::uint64_t>(note_location->offset),
          note_size);
    } catch (const ParseError& error) {
      result.status = ModuleStatus::Malformed;
      result.detail = "module PT_NOTE is malformed: " +
                      std::string(error.what());
      return result;
    }

    for (const NoteRecord& note : module_notes) {
      if (note.name == "GNU" && note.name_size == 4 &&
          note.type == elf::NT_GNU_BUILD_ID && note.desc.size > 0) {
        result.status = ModuleStatus::Found;
        result.build_id =
            hex_string(note.desc.data, note.desc.size);
        result.detail.clear();
        return result;
      }
    }
  }

  if (note_segment_incomplete && saw_note_segment) {
    result.status = ModuleStatus::HeaderUnavailable;
    result.detail =
        "module PT_NOTE bytes are not fully present in the core image";
  } else {
    result.status = ModuleStatus::NoBuildId;
    result.detail = "module has no GNU build-id note";
  }
  return result;
}

ModuleBuildId CoreDump::build_id_for_va(std::uint64_t va) const {
  const FileMapping* mapping = mapping_for_va(va);
  if (mapping == nullptr) {
    ModuleBuildId result;
    result.status = ModuleStatus::HeaderUnavailable;
    result.detail = "virtual address is not covered by an NT_FILE mapping";
    return result;
  }
  return build_id_for_mapping(*mapping);
}

std::vector<ModuleBuildId> CoreDump::modules() const {
  std::vector<ModuleBuildId> result;
  std::vector<std::pair<std::string, std::uint64_t>> seen;
  for (const FileMapping& mapping : mappings_.entries) {
    ModuleBuildId module = build_id_for_mapping(mapping);
    const std::pair<std::string, std::uint64_t> key{module.path,
                                                   module.module_base};
    bool duplicate = false;
    for (const auto& existing : seen) {
      if (existing == key) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) {
      seen.push_back(key);
      result.push_back(std::move(module));
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// Instruction pointer resolution
// ---------------------------------------------------------------------------
AddressResolution CoreDump::resolve(std::uint64_t ip,
                                    const SymbolIndex& symbols) const {
  AddressResolution result;
  const FileMapping* mapping = mapping_for_va(ip);
  if (mapping == nullptr) {
    result.status = ResolutionStatus::Unmapped;
    return result;
  }

  result.module_path = mapping->path;
  const std::uint64_t delta = ip - mapping->start;
  if (mapping->file_offset >
      std::numeric_limits<std::uint64_t>::max() - delta) {
    result.file_relative_offset = std::numeric_limits<std::uint64_t>::max();
  } else {
    result.file_relative_offset = mapping->file_offset + delta;
  }

  const ModuleBuildId module = build_id_for_mapping(*mapping);
  if (module.status == ModuleStatus::NoBuildId) {
    result.status = ResolutionStatus::NoBuildId;
    return result;
  }
  if (module.status != ModuleStatus::Found) {
    result.status = ResolutionStatus::ModuleHeaderUnavailable;
    result.build_id.clear();
    return result;
  }
  result.build_id = module.build_id;

  const std::vector<Symbol>* symbol_set = symbols.symbols_for(module.build_id);
  if (symbol_set == nullptr) {
    result.status = ResolutionStatus::NoSymbols;
    return result;
  }
  const std::optional<SymbolHit> hit =
      symbols.find(module.build_id, result.file_relative_offset);
  if (!hit) {
    result.status = ResolutionStatus::SymbolNotFound;
    return result;
  }

  result.status = ResolutionStatus::Resolved;
  result.symbol_name = hit->symbol->name;
  result.symbol_address = hit->symbol->address;
  result.symbol_size = hit->symbol->size;
  result.symbol_offset = hit->offset;
  result.within_symbol = hit->within_size;
  return result;
}

}  // namespace coredump
