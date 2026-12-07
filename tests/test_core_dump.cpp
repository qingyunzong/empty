#include "core_dump/core_dump.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

using coredump::ByteView;
using coredump::CoreDump;
using coredump::ErrorCode;
using coredump::ParseError;

int g_failures = 0;

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: "           \
                << #condition << "\n";                                         \
      ++g_failures;                                                            \
    }                                                                          \
  } while (false)

#define CHECK_EQ(actual, expected)                                             \
  do {                                                                         \
    const auto& check_actual = (actual);                                      \
    const auto& check_expected = (expected);                                  \
    if (!(check_actual == check_expected)) {                                   \
      std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK_EQ failed: "       \
                << #actual << " == " << #expected << " (actual="             \
                << check_actual << ", expected=" << check_expected << ")\n";  \
      ++g_failures;                                                            \
    }                                                                          \
  } while (false)

// ---------------------------------------------------------------------------
// Small byte builder used by the synthetic core fixtures.
// ---------------------------------------------------------------------------
struct Blob {
  std::vector<std::uint8_t> bytes;

  std::size_t size() const { return bytes.size(); }

  void resize(std::size_t size) { bytes.resize(size, 0); }

  void u8(std::uint8_t value) { bytes.push_back(value); }

  void u16(std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xff));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
  }

  void u32(std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      bytes.push_back(static_cast<std::uint8_t>((value >> shift) & 0xff));
    }
  }

  void u64(std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      bytes.push_back(static_cast<std::uint8_t>((value >> shift) & 0xff));
    }
  }

  void append(const std::vector<std::uint8_t>& other) {
    bytes.insert(bytes.end(), other.begin(), other.end());
  }

  void append(const std::string& text) {
    bytes.insert(bytes.end(), text.begin(), text.end());
  }

  void pad_to(std::size_t size) {
    if (bytes.size() < size) {
      bytes.resize(size, 0);
    }
  }

  void pad4() {
    while (bytes.size() % 4 != 0) {
      bytes.push_back(0);
    }
  }

  void put16(std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value & 0xff);
    bytes[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xff);
  }

  void put32(std::size_t offset, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      bytes[offset + static_cast<std::size_t>(shift / 8)] =
          static_cast<std::uint8_t>((value >> shift) & 0xff);
    }
  }

  void put64(std::size_t offset, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      bytes[offset + static_cast<std::size_t>(shift / 8)] =
          static_cast<std::uint8_t>((value >> shift) & 0xff);
    }
  }
};

std::string hex_bytes(const std::uint8_t* data, std::size_t size) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(kHex[data[i] >> 4]);
    out.push_back(kHex[data[i] & 0x0f]);
  }
  return out;
}

std::string hex_bytes(const std::vector<std::uint8_t>& bytes) {
  return hex_bytes(bytes.data(), bytes.size());
}

std::vector<std::uint8_t> concat(
    const std::vector<std::uint8_t>& first,
    const std::vector<std::uint8_t>& second) {
  std::vector<std::uint8_t> out = first;
  out.insert(out.end(), second.begin(), second.end());
  return out;
}

std::vector<std::uint8_t> make_note(const std::string& raw_name,
                                    std::uint32_t type,
                                    const std::vector<std::uint8_t>& desc) {
  Blob note;
  note.u32(static_cast<std::uint32_t>(raw_name.size()));
  note.u32(static_cast<std::uint32_t>(desc.size()));
  note.u32(type);
  note.append(raw_name);
  note.pad4();
  note.append(desc);
  note.pad4();
  return note.bytes;
}

std::vector<std::uint8_t> make_prstatus(
    std::uint32_t tid, std::int32_t signal, std::int32_t code,
    const std::array<std::uint64_t, 27>& registers) {
  Blob desc;
  desc.u32(static_cast<std::uint32_t>(signal));
  desc.u32(static_cast<std::uint32_t>(code));
  desc.u32(0);  // si_errno
  desc.u16(static_cast<std::uint16_t>(signal));  // pr_cursig
  desc.pad_to(16);
  desc.u64(0);  // pr_sigpend
  desc.u64(0);  // pr_sighold
  desc.u32(tid);
  desc.u32(0);  // pr_ppid
  desc.u32(0);  // pr_pgrp
  desc.u32(0);  // pr_sid
  for (int i = 0; i < 4; ++i) {  // utime, stime, cutime, cstime
    desc.u64(0);
    desc.u64(0);
  }
  for (std::uint64_t value : registers) {
    desc.u64(value);
  }
  desc.u32(0);  // pr_fpvalid
  desc.pad_to(336);
  return desc.bytes;
}

struct MappingSpec {
  std::uint64_t start;
  std::uint64_t end;
  std::uint64_t file_offset;
  std::string path;
};

std::vector<std::uint8_t> make_file_note(
    const std::vector<MappingSpec>& mappings, std::uint64_t page_size) {
  Blob desc;
  desc.u64(mappings.size());
  desc.u64(page_size);
  for (const MappingSpec& mapping : mappings) {
    desc.u64(mapping.start);
    desc.u64(mapping.end);
    desc.u64(mapping.file_offset);
  }
  for (const MappingSpec& mapping : mappings) {
    desc.append(mapping.path);
    desc.u8(0);
  }
  return desc.bytes;
}

std::vector<std::uint8_t> make_auxv(
    const std::vector<std::pair<std::uint64_t, std::uint64_t>>& entries) {
  Blob desc;
  for (const auto& entry : entries) {
    desc.u64(entry.first);
    desc.u64(entry.second);
  }
  return desc.bytes;
}

std::vector<std::uint8_t> make_module(const std::vector<std::uint8_t>& build_id,
                                      std::uint64_t entry,
                                      bool include_build_id = true) {
  Blob module;
  module.resize(0x1000);
  module.bytes[0] = 0x7f;
  module.bytes[1] = 'E';
  module.bytes[2] = 'L';
  module.bytes[3] = 'F';
  module.bytes[4] = 2;  // ELFCLASS64
  module.bytes[5] = 1;  // ELFDATA2LSB
  module.bytes[6] = 1;  // EV_CURRENT
  module.put16(16, coredump::elf::ET_DYN);
  module.put16(18, coredump::elf::EM_X86_64);
  module.put32(20, 1);
  module.put64(24, entry);
  module.put64(32, 64);  // e_phoff
  module.put64(40, 0);
  module.put32(48, 0);
  module.put16(52, 64);
  module.put16(54, 56);
  module.put16(56, include_build_id ? 1 : 0);
  module.put16(58, 0);
  module.put16(60, 0);
  module.put16(62, 0);

  if (!include_build_id) {
    return module.bytes;
  }

  const std::vector<std::uint8_t> build_note =
      make_note(std::string("GNU\0", 4), coredump::elf::NT_GNU_BUILD_ID,
                build_id);
  // PT_NOTE program header.
  module.put32(64, coredump::elf::PT_NOTE);
  module.put32(68, 4);  // PF_R
  module.put64(72, 0x100);
  module.put64(80, 0x100);
  module.put64(88, 0);
  module.put64(96, build_note.size());
  module.put64(104, build_note.size());
  module.put64(112, 4);

  for (std::size_t i = 0; i < build_note.size(); ++i) {
    module.bytes[0x100 + i] = build_note[i];
  }
  return module.bytes;
}

struct ProgramSpec {
  std::uint32_t type;
  std::uint32_t flags;
  std::uint64_t offset;
  std::uint64_t vaddr;
  std::uint64_t filesz;
  std::uint64_t memsz;
  std::uint64_t align;
};

std::vector<std::uint8_t> assemble_core(
    const std::vector<ProgramSpec>& programs,
    const std::vector<std::pair<std::uint64_t, std::vector<std::uint8_t>>>&
        placements,
    std::size_t total_size) {
  Blob image;
  image.resize(total_size);
  image.bytes[0] = 0x7f;
  image.bytes[1] = 'E';
  image.bytes[2] = 'L';
  image.bytes[3] = 'F';
  image.bytes[4] = 2;  // ELFCLASS64
  image.bytes[5] = 1;  // ELFDATA2LSB
  image.bytes[6] = 1;  // EV_CURRENT
  image.put16(16, coredump::elf::ET_CORE);
  image.put16(18, coredump::elf::EM_X86_64);
  image.put32(20, 1);
  image.put64(24, 0);
  image.put64(32, 64);
  image.put64(40, 0);
  image.put32(48, 0);
  image.put16(52, 64);
  image.put16(54, 56);
  image.put16(56, static_cast<std::uint16_t>(programs.size()));
  image.put16(58, 0);
  image.put16(60, 0);
  image.put16(62, 0);

  for (std::size_t i = 0; i < programs.size(); ++i) {
    const std::size_t base = 64 + i * 56;
    const ProgramSpec& program = programs[i];
    image.put32(base, program.type);
    image.put32(base + 4, program.flags);
    image.put64(base + 8, program.offset);
    image.put64(base + 16, program.vaddr);
    image.put64(base + 24, 0);
    image.put64(base + 32, program.filesz);
    image.put64(base + 40, program.memsz);
    image.put64(base + 48, program.align);
  }

  for (const auto& placement : placements) {
    const std::uint64_t offset = placement.first;
    if (offset > total_size ||
        placement.second.size() > total_size - static_cast<std::size_t>(offset)) {
      std::cerr << "fixture placement is out of range\n";
      std::abort();
    }
    for (std::size_t i = 0; i < placement.second.size(); ++i) {
      image.bytes[static_cast<std::size_t>(offset) + i] = placement.second[i];
    }
  }
  return image.bytes;
}

// ---------------------------------------------------------------------------
// Full fixture: two threads, five file mappings, auxv, two modules with
// embedded GNU build-ids, and deliberately non-ELF / non-backed mappings.
// ---------------------------------------------------------------------------
constexpr std::uint64_t kAppBase = 0x400000;
constexpr std::uint64_t kLibBase = 0x7f1000000000ULL;
constexpr std::uint64_t kStackBase = 0x7ffd00000000ULL;
constexpr std::uint64_t kNoBackBase = 0x70000000;
constexpr std::uint64_t kNotesOffset = 0x200;
constexpr std::uint64_t kAppOffset = 0x2000;
constexpr std::uint64_t kLibOffset = 0x4000;
constexpr std::uint64_t kStackOffset = 0x6000;
constexpr std::size_t kCoreSize = 0x7000;

constexpr std::uint64_t kAppCrashOffset = 0x812;
constexpr std::uint64_t kLibCrashOffset = 0x120;

struct Fixture {
  std::vector<std::uint8_t> image;
  std::vector<std::uint8_t> app_build_id;
  std::vector<std::uint8_t> lib_build_id;
  std::uint64_t app_ip = 0;
  std::uint64_t lib_ip = 0;
};

std::vector<std::uint8_t> make_build_id(std::uint8_t seed, std::size_t size) {
  std::vector<std::uint8_t> id(size);
  for (std::size_t i = 0; i < size; ++i) {
    id[i] = static_cast<std::uint8_t>(seed + i * 3);
  }
  return id;
}

Fixture make_full_fixture() {
  Fixture fixture;
  fixture.app_build_id = make_build_id(0x10, 20);
  fixture.lib_build_id = make_build_id(0xa0, 20);

  std::array<std::uint64_t, 27> app_regs{};
  for (std::size_t i = 0; i < app_regs.size(); ++i) {
    app_regs[i] = 0x1000 + i;
  }
  app_regs[4] = kStackBase + 0x180;   // rbp
  app_regs[16] = kAppBase + kAppCrashOffset;  // rip
  app_regs[19] = kStackBase + 0x150;  // rsp
  app_regs[17] = 0x33;                // cs
  app_regs[18] = 0x202;               // eflags
  app_regs[20] = 0x2b;                // ss
  app_regs[21] = 0x7f0000001000ULL;   // fs_base
  app_regs[22] = 0x7f0000002000ULL;   // gs_base

  std::array<std::uint64_t, 27> lib_regs{};
  for (std::size_t i = 0; i < lib_regs.size(); ++i) {
    lib_regs[i] = 0x2000 + i;
  }
  lib_regs[10] = 0xdeadbeefULL;       // rax
  lib_regs[16] = kLibBase + kLibCrashOffset;  // rip
  lib_regs[19] = 0x7ffd00001000ULL;   // rsp
  lib_regs[17] = 0x33;
  lib_regs[18] = 0x246;
  lib_regs[20] = 0x2b;

  const std::vector<std::uint8_t> thread1_note = make_note(
      std::string("CORE\0", 5), coredump::elf::NT_PRSTATUS,
      make_prstatus(4242, 11, 1, app_regs));
  const std::vector<std::uint8_t> thread2_note = make_note(
      std::string("CORE\0", 5), coredump::elf::NT_PRSTATUS,
      make_prstatus(4243, 4, 2, lib_regs));

  const std::vector<MappingSpec> mappings = {
      {kLibBase, kLibBase + 0x2000, 0,
       "/usr/lib/x86_64-linux-gnu/libsample.so"},
      {kAppBase + 0x1000, kAppBase + 0x2000, 0x1000,
       "/opt/service/bin/service"},
      {kAppBase, kAppBase + 0x1000, 0, "/opt/service/bin/service"},
      {kNoBackBase, kNoBackBase + 0x1000, 0, "/usr/lib/libnotbacked.so"},
      {kStackBase, kStackBase + 0x200, 0, "[stack]"},
  };
  const std::vector<std::uint8_t> file_note =
      make_note(std::string("CORE\0", 5), coredump::elf::NT_FILE,
                make_file_note(mappings, 4096));

  const std::vector<std::uint8_t> auxv_note = make_note(
      std::string("CORE\0", 5), coredump::elf::NT_AUXV,
      make_auxv({
          {coredump::elf::AT_PAGESZ, 4096},
          {coredump::elf::AT_PHDR, kAppBase + 0x40},
          {coredump::elf::AT_PHENT, 56},
          {coredump::elf::AT_PHNUM, 9},
          {coredump::elf::AT_ENTRY, kAppBase + 0x800},
          {coredump::elf::AT_BASE, kLibBase},
          {coredump::elf::AT_EXECFN, kStackBase + 0x40},
          {coredump::elf::AT_HWCAP, 0x12345678},
          {coredump::elf::AT_HWCAP2, 0x9abcdef0},
          {coredump::elf::AT_SECURE, 0},
          {coredump::elf::AT_RANDOM, kStackBase + 0x20},
          {coredump::elf::AT_NULL, 0},
      }));

  const std::vector<std::uint8_t> notes =
      concat(concat(concat(thread1_note, thread2_note), file_note), auxv_note);

  const std::vector<std::uint8_t> app_module =
      make_module(fixture.app_build_id, kAppBase + 0x800);
  const std::vector<std::uint8_t> lib_module =
      make_module(fixture.lib_build_id, 0x120);

  Blob stack;
  stack.resize(0x200);
  const std::string execfn = "/opt/service/bin/service";
  for (std::size_t i = 0; i < execfn.size(); ++i) {
    stack.bytes[0x40 + i] = static_cast<std::uint8_t>(execfn[i]);
  }

  const std::vector<ProgramSpec> programs = {
      {coredump::elf::PT_NOTE, 4, kNotesOffset, 0,
       static_cast<std::uint64_t>(notes.size()),
       static_cast<std::uint64_t>(notes.size()), 4},
      {coredump::elf::PT_LOAD, 5, kAppOffset, kAppBase, 0x1000, 0x1000, 0x1000},
      {coredump::elf::PT_LOAD, 5, kLibOffset, kLibBase, 0x1000, 0x1000, 0x1000},
      {coredump::elf::PT_LOAD, 6, kStackOffset, kStackBase, 0x200, 0x200,
       0x1000},
  };

  fixture.image = assemble_core(
      programs,
      {{kNotesOffset, notes},
       {kAppOffset, app_module},
       {kLibOffset, lib_module},
       {kStackOffset, stack.bytes}},
      kCoreSize);
  fixture.app_ip = kAppBase + kAppCrashOffset;
  fixture.lib_ip = kLibBase + kLibCrashOffset;
  return fixture;
}

ByteView view(const std::vector<std::uint8_t>& image) {
  return ByteView(image.data(), image.size());
}

template <typename Fn>
void expect_error(ErrorCode code, Fn&& fn, const char* label) {
  try {
    fn();
    std::cerr << label << ": expected ParseError but parsing succeeded\n";
    ++g_failures;
  } catch (const ParseError& error) {
    if (error.code() != code) {
      std::cerr << label << ": expected error code " << static_cast<int>(code)
                << " but got " << static_cast<int>(error.code()) << " ("
                << error.what() << ")\n";
      ++g_failures;
    }
  } catch (const std::exception& error) {
    std::cerr << label << ": unexpected exception: " << error.what() << "\n";
    ++g_failures;
  }
}

// Builds a minimal valid core image carrying arbitrary core notes plus one
// load segment.  Used by the malformed-record fixtures.
std::vector<std::uint8_t> make_notes_only_core(
    const std::vector<std::uint8_t>& notes,
    std::uint64_t load_vaddr = kAppBase,
    std::uint64_t load_size = 0x100) {
  Blob load;
  load.resize(static_cast<std::size_t>(load_size));
  const std::vector<ProgramSpec> programs = {
      {coredump::elf::PT_NOTE, 4, kNotesOffset, 0,
       static_cast<std::uint64_t>(notes.size()),
       static_cast<std::uint64_t>(notes.size()), 4},
      {coredump::elf::PT_LOAD, 5, 0x1000, load_vaddr, load_size, load_size,
       0x1000},
  };
  return assemble_core(programs, {{kNotesOffset, notes}, {0x1000, load.bytes}},
                       0x2000);
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------
void test_elf_header_and_notes(const Fixture& fixture) {
  CoreDump core(view(fixture.image));
  CHECK_EQ(core.header().type, coredump::elf::ET_CORE);
  CHECK_EQ(core.header().machine, coredump::elf::EM_X86_64);
  CHECK_EQ(core.header().phnum, static_cast<std::uint16_t>(4));
  CHECK_EQ(core.program_headers().size(), static_cast<std::size_t>(4));
  CHECK_EQ(core.program_headers()[0].type, coredump::elf::PT_NOTE);
  CHECK_EQ(core.program_headers()[1].type, coredump::elf::PT_LOAD);

  CHECK_EQ(core.notes().size(), static_cast<std::size_t>(4));
  CHECK_EQ(core.notes()[0].name, std::string("CORE"));
  CHECK_EQ(core.notes()[0].name_size, static_cast<std::uint32_t>(5));
  CHECK_EQ(core.notes()[0].type, coredump::elf::NT_PRSTATUS);
  CHECK_EQ(core.notes()[1].type, coredump::elf::NT_PRSTATUS);
  CHECK_EQ(core.notes()[2].type, coredump::elf::NT_FILE);
  CHECK_EQ(core.notes()[3].type, coredump::elf::NT_AUXV);
}

void test_threads(const Fixture& fixture) {
  CoreDump core(view(fixture.image));
  CHECK_EQ(core.threads().size(), static_cast<std::size_t>(2));
  if (core.threads().size() != 2) {
    return;
  }

  const coredump::ThreadContext& first = core.threads()[0];
  CHECK_EQ(first.tid, static_cast<std::uint32_t>(4242));
  CHECK_EQ(first.signal, 11);
  CHECK_EQ(first.code, 1);
  CHECK_EQ(first.cursig, 11);
  CHECK_EQ(first.regs.rip, fixture.app_ip);
  CHECK_EQ(first.regs.rsp, kStackBase + 0x150);
  CHECK_EQ(first.regs.rbp, kStackBase + 0x180);
  CHECK_EQ(first.regs.rax, static_cast<std::uint64_t>(0x1000 + 10));
  CHECK_EQ(first.regs.r15, static_cast<std::uint64_t>(0x1000 + 0));
  CHECK_EQ(first.regs.r14, static_cast<std::uint64_t>(0x1000 + 1));
  CHECK_EQ(first.regs.orig_rax, static_cast<std::uint64_t>(0x1000 + 15));
  CHECK_EQ(first.regs.cs, static_cast<std::uint64_t>(0x33));
  CHECK_EQ(first.regs.eflags, static_cast<std::uint64_t>(0x202));
  CHECK_EQ(first.regs.ss, static_cast<std::uint64_t>(0x2b));
  CHECK_EQ(first.regs.fs_base, static_cast<std::uint64_t>(0x7f0000001000ULL));
  CHECK_EQ(first.regs.gs_base, static_cast<std::uint64_t>(0x7f0000002000ULL));

  const coredump::ThreadContext& second = core.threads()[1];
  CHECK_EQ(second.tid, static_cast<std::uint32_t>(4243));
  CHECK_EQ(second.signal, 4);
  CHECK_EQ(second.code, 2);
  CHECK_EQ(second.regs.rip, fixture.lib_ip);
  CHECK_EQ(second.regs.rax, static_cast<std::uint64_t>(0xdeadbeefULL));
  CHECK_EQ(second.regs.rsp, static_cast<std::uint64_t>(0x7ffd00001000ULL));
}

void test_file_mappings(const Fixture& fixture) {
  const CoreDump core(view(fixture.image));
  const coredump::FileMappingTable& table = core.file_mappings();
  CHECK_EQ(table.page_size, static_cast<std::uint64_t>(4096));
  CHECK_EQ(table.entries.size(), static_cast<std::size_t>(5));
  if (table.entries.size() != 5) {
    return;
  }

  // Sorted by start even though the NT_FILE payload was not sorted.
  CHECK_EQ(table.entries[0].start, kAppBase);
  CHECK_EQ(table.entries[0].end, kAppBase + 0x1000);
  CHECK_EQ(table.entries[0].file_offset, static_cast<std::uint64_t>(0));
  CHECK_EQ(table.entries[0].path, std::string("/opt/service/bin/service"));
  CHECK_EQ(table.entries[1].start, kAppBase + 0x1000);
  CHECK_EQ(table.entries[1].file_offset, static_cast<std::uint64_t>(0x1000));
  CHECK_EQ(table.entries[2].start, kNoBackBase);
  CHECK_EQ(table.entries[3].start, kLibBase);
  CHECK_EQ(table.entries[3].path,
           std::string("/usr/lib/x86_64-linux-gnu/libsample.so"));
  CHECK_EQ(table.entries[4].start, kStackBase);

  CHECK(table.find(kAppBase) == &table.entries[0]);
  CHECK(table.find(kAppBase + 0x0fff) == &table.entries[0]);
  CHECK(table.find(kAppBase + 0x1000) == &table.entries[1]);
  CHECK(table.find(kAppBase + 0x2000) == nullptr);  // hole after text/data
  CHECK(table.find(0x500000) == nullptr);
}

void test_auxv(const Fixture& fixture) {
  const CoreDump core(view(fixture.image));
  CHECK(core.has_auxv());
  const coredump::AuxiliaryVector& auxv = core.auxv();
  CHECK(auxv.at_pagesz.has_value());
  CHECK_EQ(auxv.at_pagesz.value_or(0), static_cast<std::uint64_t>(4096));
  CHECK_EQ(auxv.at_phent.value_or(0), static_cast<std::uint64_t>(56));
  CHECK_EQ(auxv.at_phnum.value_or(0), static_cast<std::uint64_t>(9));
  CHECK_EQ(auxv.at_entry.value_or(0), kAppBase + 0x800);
  CHECK_EQ(auxv.at_base.value_or(0), kLibBase);
  CHECK_EQ(auxv.at_execfn.value_or(0), kStackBase + 0x40);
  CHECK_EQ(auxv.at_hwcap.value_or(0), static_cast<std::uint64_t>(0x12345678));
  CHECK_EQ(auxv.at_hwcap2.value_or(0),
           static_cast<std::uint64_t>(0x9abcdef0));
  CHECK_EQ(auxv.get(coredump::elf::AT_PAGESZ).value_or(0),
           static_cast<std::uint64_t>(4096));
  CHECK_EQ(auxv.get(coredump::elf::AT_EXECFN).value_or(0),
           kStackBase + 0x40);

  const auto location = core.locate_va(kStackBase + 0x40);
  CHECK(location.has_value());
  if (location.has_value()) {
    const std::string expected_execfn = "/opt/service/bin/service";
    CHECK(location->available >= expected_execfn.size());
    std::string execfn(
        reinterpret_cast<const char*>(fixture.image.data() + location->offset),
        expected_execfn.size());
    CHECK_EQ(execfn, expected_execfn);
  }
}

void test_build_ids(const Fixture& fixture) {
  const CoreDump core(view(fixture.image));

  const coredump::FileMapping* app_mapping = core.mapping_for_va(kAppBase);
  CHECK(app_mapping != nullptr);
  if (app_mapping != nullptr) {
    const coredump::ModuleBuildId app =
        core.build_id_for_mapping(*app_mapping);
    CHECK(app.status == coredump::ModuleStatus::Found);
    CHECK_EQ(app.build_id, hex_bytes(fixture.app_build_id));
    CHECK_EQ(app.module_base, kAppBase);
    CHECK_EQ(app.path, std::string("/opt/service/bin/service"));
  }

  const coredump::ModuleBuildId lib = core.build_id_for_va(kLibBase + 0x100);
  CHECK(lib.status == coredump::ModuleStatus::Found);
  CHECK_EQ(lib.build_id, hex_bytes(fixture.lib_build_id));
  CHECK_EQ(lib.module_base, kLibBase);

  // A mapping whose virtual range has no core PT_LOAD backing.
  const coredump::ModuleBuildId no_back = core.build_id_for_va(kNoBackBase);
  CHECK(no_back.status == coredump::ModuleStatus::HeaderUnavailable);
  CHECK(no_back.build_id.empty());

  // A mapped, backed region that is not an ELF image.
  const coredump::ModuleBuildId stack = core.build_id_for_va(kStackBase);
  CHECK(stack.status == coredump::ModuleStatus::NotElf);

  // Every module is discoverable, with the two mappings of the executable
  // deduplicated into one entry.
  const std::vector<coredump::ModuleBuildId> all_modules = core.modules();
  CHECK_EQ(all_modules.size(), static_cast<std::size_t>(4));
  CHECK(all_modules[0].status == coredump::ModuleStatus::Found);
  CHECK_EQ(all_modules[0].path, std::string("/opt/service/bin/service"));
  CHECK_EQ(all_modules[0].build_id, hex_bytes(fixture.app_build_id));
  CHECK(all_modules[1].status == coredump::ModuleStatus::HeaderUnavailable);
  CHECK(all_modules[2].status == coredump::ModuleStatus::Found);
  CHECK_EQ(all_modules[2].build_id, hex_bytes(fixture.lib_build_id));
  CHECK(all_modules[3].status == coredump::ModuleStatus::NotElf);
}

coredump::SymbolIndex make_symbol_index(const Fixture& fixture) {
  coredump::SymbolIndex index;
  index.add_module(hex_bytes(fixture.app_build_id),
                   {
                       {0x800, 0x40, "crash_handler"},
                       {0x900, 0, "zero_length_marker"},
                       {0xa00, 0x20, "after_zero"},
                   });
  index.add_module(hex_bytes(fixture.lib_build_id),
                   {
                       {0x100, 0x30, "lib_boom"},
                       {0x180, 0x10, "lib_later"},
                   });
  return index;
}

void test_symbolization(const Fixture& fixture) {
  const CoreDump core(view(fixture.image));
  const coredump::SymbolIndex index = make_symbol_index(fixture);

  const coredump::AddressResolution app =
      core.resolve(fixture.app_ip, index);
  CHECK(app.status == coredump::ResolutionStatus::Resolved);
  CHECK_EQ(app.module_path, std::string("/opt/service/bin/service"));
  CHECK_EQ(app.build_id, hex_bytes(fixture.app_build_id));
  CHECK_EQ(app.file_relative_offset, kAppCrashOffset);
  CHECK_EQ(app.symbol_name, std::string("crash_handler"));
  CHECK_EQ(app.symbol_address, static_cast<std::uint64_t>(0x800));
  CHECK_EQ(app.symbol_offset, static_cast<std::uint64_t>(0x12));
  CHECK_EQ(app.symbol_size, static_cast<std::uint64_t>(0x40));
  CHECK(app.within_symbol);

  const coredump::AddressResolution lib =
      core.resolve(fixture.lib_ip, index);
  CHECK(lib.status == coredump::ResolutionStatus::Resolved);
  CHECK_EQ(lib.module_path,
           std::string("/usr/lib/x86_64-linux-gnu/libsample.so"));
  CHECK_EQ(lib.build_id, hex_bytes(fixture.lib_build_id));
  CHECK_EQ(lib.file_relative_offset, kLibCrashOffset);
  CHECK_EQ(lib.symbol_name, std::string("lib_boom"));
  CHECK_EQ(lib.symbol_offset, static_cast<std::uint64_t>(0x20));
  CHECK(lib.within_symbol);

  // Zero-length symbol: nearest preceding is still returned, but the hit is
  // outside a declared size.
  const coredump::AddressResolution zero =
      core.resolve(kAppBase + 0x905, index);
  CHECK(zero.status == coredump::ResolutionStatus::Resolved);
  CHECK_EQ(zero.symbol_name, std::string("zero_length_marker"));
  CHECK_EQ(zero.symbol_address, static_cast<std::uint64_t>(0x900));
  CHECK_EQ(zero.symbol_offset, static_cast<std::uint64_t>(5));
  CHECK(!zero.within_symbol);

  const coredump::AddressResolution zero_exact =
      core.resolve(kAppBase + 0x900, index);
  CHECK(zero_exact.status == coredump::ResolutionStatus::Resolved);
  CHECK_EQ(zero_exact.symbol_offset, static_cast<std::uint64_t>(0));
  CHECK(zero_exact.within_symbol);

  // Address in the data mapping: still resolves against the same module base
  // and produces a module-file-relative offset.
  const coredump::AddressResolution data =
      core.resolve(kAppBase + 0x1a05, index);
  CHECK(data.status == coredump::ResolutionStatus::Resolved);
  CHECK_EQ(data.file_relative_offset, static_cast<std::uint64_t>(0x1a05));
  CHECK_EQ(data.symbol_name, std::string("after_zero"));

  // Holes between mappings.
  const coredump::AddressResolution hole =
      core.resolve(0x500000, index);
  CHECK(hole.status == coredump::ResolutionStatus::Unmapped);
  CHECK(hole.module_path.empty());

  // Module known but no symbol set registered.
  const coredump::SymbolIndex empty;
  const coredump::AddressResolution no_symbols =
      core.resolve(fixture.app_ip, empty);
  CHECK(no_symbols.status == coredump::ResolutionStatus::NoSymbols);
  CHECK_EQ(no_symbols.build_id, hex_bytes(fixture.app_build_id));

  // Symbol set exists but every symbol is above the query offset.
  coredump::SymbolIndex higher;
  higher.add_module(hex_bytes(fixture.app_build_id),
                    {{0x2000, 0x10, "too_high"}});
  const coredump::AddressResolution not_found =
      core.resolve(kAppBase + 0x100, higher);
  CHECK(not_found.status == coredump::ResolutionStatus::SymbolNotFound);
  CHECK_EQ(not_found.file_relative_offset, static_cast<std::uint64_t>(0x100));
  CHECK(not_found.symbol_name.empty());

  // Non-ELF module: IP maps, but no build-id/symbol can be produced.
  const coredump::AddressResolution stack =
      core.resolve(kStackBase + 0x10, index);
  CHECK(stack.status == coredump::ResolutionStatus::ModuleHeaderUnavailable);
}

void test_symbol_index_rules(const Fixture& fixture) {
  // Build-id normalization accepts uppercase and 0x prefixes.
  coredump::SymbolIndex index;
  std::string upper = hex_bytes(fixture.app_build_id);
  for (char& c : upper) {
    if (c >= 'a' && c <= 'f') {
      c = static_cast<char>(c - 'a' + 'A');
    }
  }
  index.add_module("0x" + upper, {{0x10, 1, "upper"}});
  CHECK(index.has(hex_bytes(fixture.app_build_id)));
  CHECK_EQ(index.symbol_count(hex_bytes(fixture.app_build_id)),
           static_cast<std::size_t>(1));

  // Unsorted input is sorted internally.
  index.add_module(hex_bytes(fixture.lib_build_id),
                   {{0x300, 1, "third"}, {0x100, 1, "first"},
                    {0x200, 1, "second"}});
  const auto hit = index.find(hex_bytes(fixture.lib_build_id), 0x250);
  CHECK(hit.has_value());
  if (hit.has_value()) {
    CHECK_EQ(hit->symbol->name, std::string("second"));
    CHECK_EQ(hit->offset, static_cast<std::uint64_t>(0x50));
  }
}

void test_negative_fixtures(const Fixture& fixture) {
  // 1) A note whose declared descriptor runs past its PT_NOTE segment.
  Blob truncated_note;
  truncated_note.u32(5);   // namesz ("CORE\0")
  truncated_note.u32(64);  // descsz, but only 8 descriptor bytes follow
  truncated_note.u32(coredump::elf::NT_PRSTATUS);
  truncated_note.append(std::string("CORE\0", 5));
  truncated_note.pad4();
  for (int i = 0; i < 8; ++i) {
    truncated_note.u8(0);
  }
  const std::vector<std::uint8_t> truncated_notes =
      make_note(std::string("CORE\0", 5), coredump::elf::NT_PRSTATUS,
                make_prstatus(77, 11, 1, std::array<std::uint64_t, 27>{}));
  const std::vector<std::uint8_t> bad_note_core =
      make_notes_only_core(concat(truncated_notes, truncated_note.bytes));
  expect_error(
      ErrorCode::TruncatedNote,
      [&bad_note_core]() { CoreDump core(view(bad_note_core)); },
      "truncated note descriptor");

  // 2) NT_FILE count says two mappings but the path list lacks a terminator.
  const std::vector<MappingSpec> two_mappings = {
      {kAppBase, kAppBase + 0x1000, 0, "/bin/x"},
      {kAppBase + 0x1000, kAppBase + 0x2000, 0x1000, "/bin/y"},
  };
  std::vector<std::uint8_t> file_note = make_file_note(two_mappings, 4096);
  // Remove the final NUL terminator of the second path.
  file_note.pop_back();
  const std::vector<std::uint8_t> bad_file_core = make_notes_only_core(
      make_note(std::string("CORE\0", 5), coredump::elf::NT_FILE, file_note));
  expect_error(
      ErrorCode::BadFileNote,
      [&bad_file_core]() { CoreDump core(view(bad_file_core)); },
      "truncated NT_FILE path list");

  // 3) Overlapping NT_FILE ranges are rejected explicitly.
  const std::vector<MappingSpec> overlapping = {
      {kAppBase, kAppBase + 0x2000, 0, "/bin/a"},
      {kAppBase + 0x1000, kAppBase + 0x3000, 0, "/bin/b"},
  };
  const std::vector<std::uint8_t> overlap_core = make_notes_only_core(
      make_note(std::string("CORE\0", 5), coredump::elf::NT_FILE,
                make_file_note(overlapping, 4096)));
  expect_error(
      ErrorCode::OverlappingMapping,
      [&overlap_core]() { CoreDump core(view(overlap_core)); },
      "overlapping NT_FILE mappings");

  // 4) A PT_LOAD whose file range runs beyond the image.
  std::vector<std::uint8_t> out_of_bounds = fixture.image;
  // Program header 1 starts at 64 + 56; p_offset is at +8.
  Blob patch;
  patch.bytes = out_of_bounds;
  patch.put64(64 + 56 + 8, static_cast<std::uint64_t>(kCoreSize + 1));
  expect_error(
      ErrorCode::OutOfBounds,
      [&patch]() { CoreDump core(view(patch.bytes)); },
      "out-of-bounds PT_LOAD");

  // 5) Program header table beyond EOF.
  Blob bad_phoff = patch;
  bad_phoff.bytes = fixture.image;
  bad_phoff.put64(32, static_cast<std::uint64_t>(kCoreSize + 1));
  expect_error(
      ErrorCode::BadProgramHeader,
      [&bad_phoff]() { CoreDump core(view(bad_phoff.bytes)); },
      "program header table beyond EOF");

  // 6) NT_AUXV without AT_NULL.
  const std::vector<std::uint8_t> bad_auxv_core = make_notes_only_core(
      make_note(std::string("CORE\0", 5), coredump::elf::NT_AUXV,
                make_auxv({{coredump::elf::AT_PAGESZ, 4096}})));
  expect_error(
      ErrorCode::BadAuxv,
      [&bad_auxv_core]() { CoreDump core(view(bad_auxv_core)); },
      "NT_AUXV without AT_NULL");

  // 7) Empty note name.
  Blob empty_name_note;
  empty_name_note.u32(0);
  empty_name_note.u32(0);
  empty_name_note.u32(coredump::elf::NT_PRSTATUS);
  const std::vector<std::uint8_t> empty_name_core =
      make_notes_only_core(empty_name_note.bytes);
  expect_error(
      ErrorCode::BadNote,
      [&empty_name_core]() { CoreDump core(view(empty_name_core)); },
      "note with empty name");
}

void test_header_rejections(const Fixture& fixture) {
  auto mutate = [&fixture](std::size_t offset, std::uint8_t value) {
    std::vector<std::uint8_t> image = fixture.image;
    image[offset] = value;
    return image;
  };

  {
    std::vector<std::uint8_t> image = fixture.image;
    image.resize(63);
    expect_error(
        ErrorCode::Truncated,
        [&image]() { CoreDump core(view(image)); },
        "short image");
  }
  {
    const std::vector<std::uint8_t> image = mutate(0, 'X');
    expect_error(
        ErrorCode::BadMagic,
        [&image]() { CoreDump core(view(image)); },
        "bad magic");
  }
  {
    const std::vector<std::uint8_t> image = mutate(4, 1);
    expect_error(
        ErrorCode::UnsupportedClass,
        [&image]() { CoreDump core(view(image)); },
        "ELFCLASS32");
  }
  {
    const std::vector<std::uint8_t> image = mutate(5, 2);
    expect_error(
        ErrorCode::UnsupportedEndianness,
        [&image]() { CoreDump core(view(image)); },
        "big-endian");
  }
  {
    const std::vector<std::uint8_t> image = mutate(16, 3);  // ET_DYN
    expect_error(
        ErrorCode::UnsupportedType,
        [&image]() { CoreDump core(view(image)); },
        "non-core ELF");
  }
  {
    const std::vector<std::uint8_t> image = mutate(18, 3);  // EM_386
    expect_error(
        ErrorCode::UnsupportedMachine,
        [&image]() { CoreDump core(view(image)); },
        "non-x86-64 ELF");
  }
  {
    const std::vector<std::uint8_t> image = mutate(52, 0);  // e_ehsize
    expect_error(
        ErrorCode::BadElfHeader,
        [&image]() { CoreDump core(view(image)); },
        "bad e_ehsize");
  }
  {
    std::vector<std::uint8_t> image = fixture.image;
    image[54] = 32;  // e_phentsize
    expect_error(
        ErrorCode::BadElfHeader,
        [&image]() { CoreDump core(view(image)); },
        "bad e_phentsize");
  }
  {
    std::vector<std::uint8_t> image = fixture.image;
    image[56] = 0;  // e_phnum
    image[57] = 0;
    expect_error(
        ErrorCode::BadElfHeader,
        [&image]() { CoreDump core(view(image)); },
        "zero e_phnum");
  }
  {
    std::vector<std::uint8_t> image = fixture.image;
    image[32] = 0;  // e_phoff low byte -> 0, overlapping ELF header
    image[33] = 0;
    image[34] = 0;
    image[35] = 0;
    image[36] = 0;
    image[37] = 0;
    image[38] = 0;
    image[39] = 0;
    expect_error(
        ErrorCode::BadElfHeader,
        [&image]() { CoreDump core(view(image)); },
        "phoff overlapping ELF header");
  }
}

void test_no_build_id_and_non_elf() {
  // A valid ET_DYN module with no program headers and therefore no build-id.
  const std::vector<std::uint8_t> plain_module =
      make_module({}, 0, false);
  const std::vector<std::uint8_t> file_note = make_note(
      std::string("CORE\0", 5), coredump::elf::NT_FILE,
      make_file_note({{kAppBase, kAppBase + 0x1000, 0, "/bin/plain"}}, 4096));
  const std::vector<std::uint8_t> auxv_note = make_note(
      std::string("CORE\0", 5), coredump::elf::NT_AUXV,
      make_auxv({{coredump::elf::AT_PAGESZ, 4096},
                 {coredump::elf::AT_NULL, 0}}));
  const std::vector<std::uint8_t> notes = concat(file_note, auxv_note);
  const std::vector<std::uint8_t> image = assemble_core(
      {{coredump::elf::PT_NOTE, 4, kNotesOffset, 0,
        static_cast<std::uint64_t>(notes.size()),
        static_cast<std::uint64_t>(notes.size()), 4},
       {coredump::elf::PT_LOAD, 5, kAppOffset, kAppBase, 0x1000, 0x1000,
        0x1000}},
      {{kNotesOffset, notes}, {kAppOffset, plain_module}}, 0x4000);

  const CoreDump core(view(image));
  const coredump::ModuleBuildId module = core.build_id_for_va(kAppBase);
  CHECK(module.status == coredump::ModuleStatus::NoBuildId);
  CHECK(module.build_id.empty());

  const coredump::AddressResolution resolution =
      core.resolve(kAppBase + 0x80, coredump::SymbolIndex{});
  CHECK(resolution.status == coredump::ResolutionStatus::NoBuildId);
}

}  // namespace

int main() {
  const Fixture fixture = make_full_fixture();

  test_elf_header_and_notes(fixture);
  test_threads(fixture);
  test_file_mappings(fixture);
  test_auxv(fixture);
  test_build_ids(fixture);
  test_symbolization(fixture);
  test_symbol_index_rules(fixture);
  test_negative_fixtures(fixture);
  test_header_rejections(fixture);
  test_no_build_id_and_non_elf();

  if (g_failures == 0) {
    std::cout << "all core-dump tests passed\n";
    return 0;
  }
  std::cerr << g_failures << " check(s) failed\n";
  return 1;
}
