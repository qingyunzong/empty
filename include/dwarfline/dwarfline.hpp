// SPDX-License-Identifier: Apache-2.0
//
// dwarfline.hpp — Embeddable, hardening-oriented DWARF .debug_line
// (DWARF v2/v3/v4/v5 line number program) state-machine decoder.
//
// Design goals:
//   * C++20, no exceptions, no RTTI, no heap outside explicit budget caps.
//   * Every malformed/truncated/overflowing input yields a reported error
//     (ErrorCode) instead of UB, hangs or corrupted address mapping.
//   * Bounded LEB128 (<=10 bytes), checked 64-bit arithmetic, bounded table
//     indices, bounded opcode operands.
//   * Deterministic per-instance scratch memory budget (default 2 MiB for the
//     state-machine working set; row output has a separate budget).
#ifndef DWARFLINE_DWARFLINE_HPP
#define DWARFLINE_DWARFLINE_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace dwarfline {

// Byte spans used everywhere. The decoder never owns the input bytes.
using Bytes = std::span<const std::uint8_t>;

enum class ErrorCode : std::uint8_t {
    Ok = 0,
    Truncated,            // section/unit/entry ends before the required bytes
    UnsupportedVersion,   // version outside [2, 5]
    UnsupportedDwarf,     // 64-bit-unit marker or other unknown DWARF form
    UnsupportedForm,      // header content type form we cannot evaluate
    LebTooLong,           // more than 10 LEB128 continuation bytes
    LebOverflow,          // value does not fit in the target integer
    ArithmeticOverflow,   // checked add/mul/sub/shift overflowed
    BadOpcodeBase,        // opcode_base == 0 (division by zero vector)
    BadRange,             // line_range == 0 or maximum_operations_per_insn == 0
    IndexOutOfRange,      // file/dir/isa index references an absent entry
    BadExtendedOpcode,    // extended opcode with zero/invalid length
    BadAddressSize,       // address_size not in {1,2,4,8}
    BadSegmentSize,       // segment_selector_size > 8
    BadUnitLength,        // unit_length does not contain a full program
    StrOffsetOutOfRange,  // .debug_str/.debug_line_str reference is bad
    MemoryBudgetExceeded, // configured scratch/row budget exhausted
    TrailingBytes,        // bytes remain after the declared program end
    EmptySection,         // decode called on an empty section
};

const char* errorMessage(ErrorCode code) noexcept;

// Minimal std::expected-style result without depending on <expected>.
template <typename T>
class Result {
public:
    Result(T value) : value_(std::move(value)), error_(ErrorCode::Ok) {}
    Result(ErrorCode error) : value_(), error_(error) {}

    [[nodiscard]] bool ok() const noexcept { return error_ == ErrorCode::Ok; }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] ErrorCode error() const noexcept { return error_; }
    [[nodiscard]] const T& value() const noexcept { return value_; }
    [[nodiscard]] T& value() noexcept { return value_; }

private:
    T value_;
    ErrorCode error_;
};

// A directory entry. RawIdx is the on-wire index (v5 is 0-based, legacy is
// 1-based); entries that cannot be resolved still keep their raw index.
struct DirEntry {
    std::string_view path;
    std::uint64_t rawIdx = 0;
};

// A file-name table entry.
struct FileEntry {
    std::string_view name;
    std::string_view dir;            // resolved directory text, may be empty
    std::uint64_t rawDirIdx = 0;     // on-wire directory index
    std::uint64_t mtime = 0;
    std::uint64_t size = 0;
    std::uint64_t rawIdx = 0;        // on-wire file index
};

// One emitted row of the line number matrix.
struct LineRow {
    std::uint64_t address = 0;
    std::uint64_t fileIndex = 0;       // on-wire file register at emit time
    std::uint32_t line = 0;
    std::uint32_t column = 0;
    std::uint32_t isa = 0;
    std::uint32_t discriminator = 0;
    std::uint64_t view = 0;
    const FileEntry* file = nullptr; // points into LineProgram::files
    std::uint16_t opIndex = 0;
    bool endSequence = false;
    bool basicBlock = false;
    bool prologueEnd = false;
    bool epilogueBegin = false;
    bool isStatement = false;
};

struct DecodeOptions {
    // State-machine working-set cap (header tables, strings, scratch).
    std::size_t scratchBudget = 2u * 1024u * 1024u;
    // Cap for the emitted row matrix. A 1M-row matrix needs ~40 MiB, so the
    // benchmark opts into a larger explicit budget.
    std::size_t rowBudget = 2u * 1024u * 1024u;
    // Require the cursor to land exactly on the unit/program end.
    bool strictTrailingBytes = true;
    // Auxiliary string sections referenced by line_strp/strp forms.
    Bytes lineStrSection;
    Bytes strSection;
};

struct LineProgram {
    std::uint16_t version = 0;
    bool dwarf64 = false;
    std::uint8_t addressSize = 0;
    std::uint8_t segmentSelectorSize = 0;
    std::uint64_t unitOffset = 0;      // offset of unit_length in the section
    std::uint64_t programEnd = 0;     // exclusive end offset of the unit
    std::uint64_t minInstructionLength = 1;
    std::uint8_t maximumOperationsPerInstruction = 1;
    bool defaultIsStatement = false;
    std::int8_t lineBase = 0;
    std::uint8_t lineRange = 0;
    std::uint8_t opcodeBase = 0;
    std::vector<DirEntry> directories;
    std::vector<FileEntry> files;
    std::vector<LineRow> rows;
    // Indices into rows (end_sequence excluded), sorted by address for
    // lookup. Kept as uint32 to stay cache friendly and cheap to build.
    std::vector<std::uint32_t> addressIndex;
    // Backing storage for strings copied out of .debug_str/.debug_line_str.
    // Views in directories/files may point here; keep it with the program.
    std::vector<std::vector<char>> stringChunks;

    // Resolve an address to the row that begins the containing range. Rows
    // flagged end_sequence are range terminators and never returned as a
    // source mapping. Returns nullptr when no live row covers `address`.
    [[nodiscard]] const LineRow* find(std::uint64_t address) const noexcept;
};

struct DecodedSection {
    std::vector<LineProgram> programs;
    // All live rows across programs sorted by address for a flat lookup.
    std::vector<const LineRow*> flatRows;

    [[nodiscard]] const LineRow* find(std::uint64_t address) const noexcept;
};

// Decode exactly one compilation-unit header + program starting at the
// beginning of `unit`.
Result<LineProgram> decodeLineProgram(Bytes unit,
                                      const DecodeOptions& options = {});

// Decode every unit contained in a .debug_line section.
Result<DecodedSection> decodeLineSection(Bytes section,
                                         const DecodeOptions& options = {});

} // namespace dwarfline

#endif // DWARFLINE_DWARFLINE_HPP
