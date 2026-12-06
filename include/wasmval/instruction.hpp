#pragma once

#include "wasmval/opcode.hpp"
#include "wasmval/reader.hpp"
#include "wasmval/types.hpp"

#include <cstdint>
#include <vector>

namespace wasmval {

struct BlockType {
    enum class Kind {
        Empty,
        Value,
        TypeIndex,
    };

    Kind kind = Kind::Empty;
    Type value = Type::Unknown;
    std::uint32_t type_index = 0;
};

struct MemoryImmediate {
    std::uint32_t alignment_log2 = 0;
    std::uint32_t offset = 0;
    std::uint32_t memory_index = 0;
};

struct Instruction {
    Opcode opcode = Opcode::Nop;
    std::size_t offset = 0;
    std::uint32_t index = 0;
    std::uint32_t table_index = 0;
    BlockType block_type;
    MemoryImmediate memory;
    std::int32_t i32_constant = 0;
    std::int64_t i64_constant = 0;
    std::uint32_t f32_bits = 0;
    std::uint64_t f64_bits = 0;
    std::vector<Type> select_types;
    std::vector<std::uint32_t> branch_targets;
    std::uint32_t default_target = 0;
};

class InstructionDecoder {
public:
    bool decode(Reader& reader, Instruction& instruction);
};

} // namespace wasmval
