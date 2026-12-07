#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace coredump {

// ---------------------------------------------------------------------------
// A read-only view over the bytes of an ELF core image.  The view does not own
// memory; the caller must keep the backing buffer alive for as long as parsed
// objects are used.
// ---------------------------------------------------------------------------
struct ByteView {
  const std::uint8_t* data = nullptr;
  std::size_t size = 0;

  ByteView() = default;
  ByteView(const std::uint8_t* bytes, std::size_t length)
      : data(bytes), size(length) {}

  bool empty() const noexcept { return data == nullptr || size == 0; }
};

enum class ErrorCode {
  Truncated,
  BadMagic,
  UnsupportedClass,
  UnsupportedEndianness,
  UnsupportedVersion,
  UnsupportedType,
  UnsupportedMachine,
  BadElfHeader,
  BadProgramHeader,
  OutOfBounds,
  BadNote,
  TruncatedNote,
  BadThreadStatus,
  BadFileNote,
  BadAuxv,
  OverlappingMapping,
  InvalidSymbolIndex,
};

class ParseError : public std::runtime_error {
 public:
  ParseError(ErrorCode code, const std::string& message);
  ErrorCode code() const noexcept { return code_; }

 private:
  ErrorCode code_;
};

// ELF constants used by the parser (kept local so callers need no system
// <elf.h> definitions and the ABI is identical on every host).
namespace elf {
constexpr std::uint16_t ET_EXEC = 2;
constexpr std::uint16_t ET_DYN = 3;
constexpr std::uint16_t ET_CORE = 4;
constexpr std::uint16_t EM_X86_64 = 62;

constexpr std::uint32_t PT_NULL = 0;
constexpr std::uint32_t PT_LOAD = 1;
constexpr std::uint32_t PT_NOTE = 4;

constexpr std::uint32_t NT_PRSTATUS = 1;
constexpr std::uint32_t NT_GNU_BUILD_ID = 3;
constexpr std::uint32_t NT_AUXV = 6;
constexpr std::uint32_t NT_FILE = 0x46494c45;  // "FILE"

constexpr std::uint64_t AT_NULL = 0;
constexpr std::uint64_t AT_PHDR = 3;
constexpr std::uint64_t AT_PHENT = 4;
constexpr std::uint64_t AT_PHNUM = 5;
constexpr std::uint64_t AT_PAGESZ = 6;
constexpr std::uint64_t AT_BASE = 7;
constexpr std::uint64_t AT_FLAGS = 8;
constexpr std::uint64_t AT_ENTRY = 9;
constexpr std::uint64_t AT_UID = 11;
constexpr std::uint64_t AT_EUID = 12;
constexpr std::uint64_t AT_GID = 13;
constexpr std::uint64_t AT_EGID = 14;
constexpr std::uint64_t AT_PLATFORM = 15;
constexpr std::uint64_t AT_HWCAP = 16;
constexpr std::uint64_t AT_CLKTCK = 17;
constexpr std::uint64_t AT_SECURE = 23;
constexpr std::uint64_t AT_RANDOM = 25;
constexpr std::uint64_t AT_HWCAP2 = 26;
constexpr std::uint64_t AT_EXECFN = 31;
constexpr std::uint64_t AT_SYSINFO_EHDR = 33;
constexpr std::uint64_t AT_MINSIGSTKSZ = 51;
}  // namespace elf

// ---------------------------------------------------------------------------
// ELF header and program headers
// ---------------------------------------------------------------------------
struct ElfHeader {
  std::uint16_t type = 0;
  std::uint16_t machine = 0;
  std::uint32_t version = 0;
  std::uint64_t entry = 0;
  std::uint64_t phoff = 0;
  std::uint64_t shoff = 0;
  std::uint32_t flags = 0;
  std::uint16_t ehsize = 0;
  std::uint16_t phentsize = 0;
  std::uint16_t phnum = 0;
  std::uint16_t shentsize = 0;
  std::uint16_t shnum = 0;
  std::uint16_t shstrndx = 0;
};

struct ProgramHeader {
  std::uint32_t type = 0;
  std::uint32_t flags = 0;
  std::uint64_t offset = 0;
  std::uint64_t vaddr = 0;
  std::uint64_t paddr = 0;
  std::uint64_t filesz = 0;
  std::uint64_t memsz = 0;
  std::uint64_t align = 0;
};

// A single note after PT_NOTE decoding.  `desc` points into the original
// image, so no descriptor bytes are copied during parsing.
struct NoteRecord {
  std::string name;        // namesz bytes with trailing NULs removed
  std::uint32_t name_size = 0;  // original namesz field
  std::uint32_t type = 0;
  std::size_t desc_offset = 0;  // absolute offset into the core image
  ByteView desc;
};

// ---------------------------------------------------------------------------
// Threads and x86-64 register state
// ---------------------------------------------------------------------------
struct X86_64Registers {
  std::uint64_t r15 = 0;
  std::uint64_t r14 = 0;
  std::uint64_t r13 = 0;
  std::uint64_t r12 = 0;
  std::uint64_t rbp = 0;
  std::uint64_t rbx = 0;
  std::uint64_t r11 = 0;
  std::uint64_t r10 = 0;
  std::uint64_t r9 = 0;
  std::uint64_t r8 = 0;
  std::uint64_t rax = 0;
  std::uint64_t rcx = 0;
  std::uint64_t rdx = 0;
  std::uint64_t rsi = 0;
  std::uint64_t rdi = 0;
  std::uint64_t orig_rax = 0;
  std::uint64_t rip = 0;
  std::uint64_t cs = 0;
  std::uint64_t eflags = 0;
  std::uint64_t rsp = 0;
  std::uint64_t ss = 0;
  std::uint64_t fs_base = 0;
  std::uint64_t gs_base = 0;
  std::uint64_t ds = 0;
  std::uint64_t es = 0;
  std::uint64_t fs = 0;
  std::uint64_t gs = 0;
};

struct ThreadContext {
  std::uint32_t tid = 0;      // pr_pid
  std::int32_t signal = 0;   // pr_info.si_signo
  std::int32_t code = 0;     // pr_info.si_code
  std::int32_t errno_value = 0;  // pr_info.si_errno
  std::int32_t cursig = 0;   // pr_cursig
  X86_64Registers regs;
};

// ---------------------------------------------------------------------------
// NT_FILE process mappings
// ---------------------------------------------------------------------------
struct FileMapping {
  std::uint64_t start = 0;
  std::uint64_t end = 0;
  std::uint64_t file_offset = 0;  // byte offset in the mapped module file
  std::string path;

  std::uint64_t size() const noexcept { return end - start; }
};

struct FileMappingTable {
  std::uint64_t page_size = 0;
  std::vector<FileMapping> entries;  // sorted by start, non-overlapping

  // O(log n) lookup.  Returns nullptr for an unmapped address or a hole.
  const FileMapping* find(std::uint64_t va) const noexcept;
};

// ---------------------------------------------------------------------------
// NT_AUXV
// ---------------------------------------------------------------------------
struct AuxvEntry {
  std::uint64_t type = 0;
  std::uint64_t value = 0;
};

struct AuxiliaryVector {
  std::vector<AuxvEntry> entries;
  std::optional<std::uint64_t> at_phdr;
  std::optional<std::uint64_t> at_phent;
  std::optional<std::uint64_t> at_phnum;
  std::optional<std::uint64_t> at_pagesz;
  std::optional<std::uint64_t> at_base;
  std::optional<std::uint64_t> at_flags;
  std::optional<std::uint64_t> at_entry;
  std::optional<std::uint64_t> at_uid;
  std::optional<std::uint64_t> at_euid;
  std::optional<std::uint64_t> at_gid;
  std::optional<std::uint64_t> at_egid;
  std::optional<std::uint64_t> at_platform;
  std::optional<std::uint64_t> at_hwcap;
  std::optional<std::uint64_t> at_hwcap2;
  std::optional<std::uint64_t> at_clktck;
  std::optional<std::uint64_t> at_secure;
  std::optional<std::uint64_t> at_random;
  std::optional<std::uint64_t> at_execfn;
  std::optional<std::uint64_t> at_sysinfo_ehdr;
  std::optional<std::uint64_t> at_minsigstksz;

  std::optional<std::uint64_t> get(std::uint64_t type) const noexcept;
};

// ---------------------------------------------------------------------------
// Module build-id extraction
// ---------------------------------------------------------------------------
enum class ModuleStatus {
  Found,              // ELF header + GNU build-id note decoded
  NoBuildId,          // module is ELF but has no NT_GNU_BUILD_ID
  HeaderUnavailable,  // module start is not backed by a complete core PT_LOAD
  NotElf,             // bytes at the module start are not a valid ELF image
  Malformed,          // ELF header/note layout inside the module is invalid
};

struct ModuleBuildId {
  ModuleStatus status = ModuleStatus::HeaderUnavailable;
  std::string detail;
  std::string path;
  std::uint64_t mapping_start = 0;
  std::uint64_t mapping_end = 0;
  std::uint64_t module_base = 0;  // start - file_offset
  std::string build_id;           // lowercase hex, empty unless status==Found
};

// ---------------------------------------------------------------------------
// Symbol table indexed by build-id
// ---------------------------------------------------------------------------
// Symbol addresses are module-file-relative offsets, i.e. they compare
// directly with AddressResolution::file_relative_offset.  For an ET_DYN
// module this is the usual st_value; for ET_EXEC subtract the load base.
struct Symbol {
  std::uint64_t address = 0;
  std::uint64_t size = 0;
  std::string name;
};

struct SymbolHit {
  const Symbol* symbol = nullptr;
  std::uint64_t offset = 0;  // query offset - symbol.address
  bool within_size = false;  // false for a zero-length nearest symbol hit
};

class SymbolIndex {
 public:
  // Replaces (or creates) the symbol set for `build_id`.  `symbols` may be in
  // any order and is sorted internally.  Throws InvalidSymbolIndex when the
  // build-id is empty or the symbol set has no entries.
  void add_module(const std::string& build_id, std::vector<Symbol> symbols);

  bool has(const std::string& build_id) const;
  std::size_t symbol_count(const std::string& build_id) const;
  const std::vector<Symbol>* symbols_for(const std::string& build_id) const;

  // Nearest-preceding symbol lookup in O(log n).  Zero-length symbols are
  // accepted; a hit outside a positive symbol size is still returned with
  // within_size=false so callers can attribute crashes to the nearest symbol.
  std::optional<SymbolHit> find(const std::string& build_id,
                                std::uint64_t module_offset) const;

  static std::string normalize_build_id(const std::string& build_id);

 private:
  std::map<std::string, std::vector<Symbol>> modules_;
};

// ---------------------------------------------------------------------------
// Resolution of an instruction pointer
// ---------------------------------------------------------------------------
enum class ResolutionStatus {
  Resolved,
  Unmapped,                 // address falls in no NT_FILE mapping
  ModuleHeaderUnavailable,  // mapping found, module header not recoverable
  NoBuildId,                // mapping found, module has no usable build-id
  NoSymbols,                // build-id known but no symbol set registered
  SymbolNotFound,           // symbol set exists but all addresses are higher
};

struct AddressResolution {
  ResolutionStatus status = ResolutionStatus::Unmapped;
  std::string module_path;
  std::string build_id;
  std::uint64_t file_relative_offset = 0;  // ip - mapping.start + file_offset
  std::uint64_t symbol_address = 0;
  std::uint64_t symbol_size = 0;
  std::uint64_t symbol_offset = 0;
  std::string symbol_name;
  bool within_symbol = false;
};

// ---------------------------------------------------------------------------
// Core dump parser
// ---------------------------------------------------------------------------
class CoreDump {
 public:
  // Parses and validates the entire core image.  Throws ParseError on any
  // malformed or truncated structure.  The ByteView must outlive this object.
  explicit CoreDump(ByteView image);
  static CoreDump parse(ByteView image) { return CoreDump(image); }

  ByteView image() const noexcept { return image_; }
  const ElfHeader& header() const noexcept { return header_; }
  const std::vector<ProgramHeader>& program_headers() const noexcept {
    return program_headers_;
  }
  const std::vector<NoteRecord>& notes() const noexcept { return notes_; }
  const std::vector<ThreadContext>& threads() const noexcept { return threads_; }
  const FileMappingTable& file_mappings() const noexcept { return mappings_; }
  bool has_auxv() const noexcept { return has_auxv_; }
  const AuxiliaryVector& auxv() const noexcept { return auxv_; }

  // Sorted PT_LOAD reverse lookup (vaddr -> core file offset).  Returns
  // nullopt for a hole or a virtual address not backed by file bytes.
  struct CoreLocation {
    std::size_t offset = 0;      // offset into the core image
    std::size_t available = 0;   // contiguous file-backed bytes from offset
  };
  std::optional<CoreLocation> locate_va(std::uint64_t va) const noexcept;

  // O(log n) NT_FILE mapping lookup; nullptr for holes.
  const FileMapping* mapping_for_va(std::uint64_t va) const noexcept;

  // Best-effort build-id extraction for one mapping.  The mapping start is
  // resolved through the sorted PT_LOAD table, the module's ELF header and
  // PT_NOTE GNU build-id note are then parsed from the core image.  Structural
  // anomalies are reported through ModuleBuildId::status rather than thrown,
  // because real processes map non-ELF objects such as [vdso].
  ModuleBuildId build_id_for_mapping(const FileMapping& mapping) const;

  // Convenience overload: locate the mapping covering `va` first.
  ModuleBuildId build_id_for_va(std::uint64_t va) const;

  // Attempts build-id extraction for every NT_FILE mapping and deduplicates
  // mappings that describe the same module (path + computed module base).
  // Non-ELF and unbacked mappings are included with their ModuleStatus so the
  // caller sees a complete picture rather than a silently filtered list.
  std::vector<ModuleBuildId> modules() const;

  // Maps ip -> (module_path, build_id, file_relative_offset) and, when the
  // build-id has a registered symbol set, the nearest symbol and byte offset.
  AddressResolution resolve(std::uint64_t ip, const SymbolIndex& symbols) const;

 private:
  void parse();
  void parse_program_headers();
  void parse_notes();
  void parse_threads();
  void parse_file_mappings();
  void parse_auxv();
  void sort_load_segments();

  ByteView image_;
  ElfHeader header_;
  std::vector<ProgramHeader> program_headers_;
  std::vector<ProgramHeader> loads_;  // sorted PT_LOADs with p_filesz > 0
  std::vector<NoteRecord> notes_;
  std::vector<ThreadContext> threads_;
  FileMappingTable mappings_;
  AuxiliaryVector auxv_;
  bool has_auxv_ = false;
};

}  // namespace coredump
