#include "wasmval/instruction.hpp"

#include <cstdio>
#include <string>

namespace wasmval {

const char* opcodeName(Opcode opcode) {
    switch (opcode) {
#define WASM_OPCODE_CASE(name) \
    case Opcode::name:         \
        return #name;
        WASM_OPCODE_CASE(Unreachable)
        WASM_OPCODE_CASE(Nop)
        WASM_OPCODE_CASE(Block)
        WASM_OPCODE_CASE(Loop)
        WASM_OPCODE_CASE(If)
        WASM_OPCODE_CASE(Else)
        WASM_OPCODE_CASE(End)
        WASM_OPCODE_CASE(Br)
        WASM_OPCODE_CASE(BrIf)
        WASM_OPCODE_CASE(BrTable)
        WASM_OPCODE_CASE(Return)
        WASM_OPCODE_CASE(Call)
        WASM_OPCODE_CASE(CallIndirect)
        WASM_OPCODE_CASE(Drop)
        WASM_OPCODE_CASE(Select)
        WASM_OPCODE_CASE(SelectTyped)
        WASM_OPCODE_CASE(LocalGet)
        WASM_OPCODE_CASE(LocalSet)
        WASM_OPCODE_CASE(LocalTee)
        WASM_OPCODE_CASE(GlobalGet)
        WASM_OPCODE_CASE(GlobalSet)
        WASM_OPCODE_CASE(TableGet)
        WASM_OPCODE_CASE(TableSet)
        WASM_OPCODE_CASE(I32Load)
        WASM_OPCODE_CASE(I64Load)
        WASM_OPCODE_CASE(F32Load)
        WASM_OPCODE_CASE(F64Load)
        WASM_OPCODE_CASE(I32Load8S)
        WASM_OPCODE_CASE(I32Load8U)
        WASM_OPCODE_CASE(I32Load16S)
        WASM_OPCODE_CASE(I32Load16U)
        WASM_OPCODE_CASE(I64Load8S)
        WASM_OPCODE_CASE(I64Load8U)
        WASM_OPCODE_CASE(I64Load16S)
        WASM_OPCODE_CASE(I64Load16U)
        WASM_OPCODE_CASE(I64Load32S)
        WASM_OPCODE_CASE(I64Load32U)
        WASM_OPCODE_CASE(I32Store)
        WASM_OPCODE_CASE(I64Store)
        WASM_OPCODE_CASE(F32Store)
        WASM_OPCODE_CASE(F64Store)
        WASM_OPCODE_CASE(I32Store8)
        WASM_OPCODE_CASE(I32Store16)
        WASM_OPCODE_CASE(I64Store8)
        WASM_OPCODE_CASE(I64Store16)
        WASM_OPCODE_CASE(I64Store32)
        WASM_OPCODE_CASE(MemorySize)
        WASM_OPCODE_CASE(MemoryGrow)
        WASM_OPCODE_CASE(I32Const)
        WASM_OPCODE_CASE(I64Const)
        WASM_OPCODE_CASE(F32Const)
        WASM_OPCODE_CASE(F64Const)
        WASM_OPCODE_CASE(I32Eqz)
        WASM_OPCODE_CASE(I32Eq)
        WASM_OPCODE_CASE(I32Ne)
        WASM_OPCODE_CASE(I32LtS)
        WASM_OPCODE_CASE(I32LtU)
        WASM_OPCODE_CASE(I32GtS)
        WASM_OPCODE_CASE(I32GtU)
        WASM_OPCODE_CASE(I32LeS)
        WASM_OPCODE_CASE(I32LeU)
        WASM_OPCODE_CASE(I32GeS)
        WASM_OPCODE_CASE(I32GeU)
        WASM_OPCODE_CASE(I64Eqz)
        WASM_OPCODE_CASE(I64Eq)
        WASM_OPCODE_CASE(I64Ne)
        WASM_OPCODE_CASE(I64LtS)
        WASM_OPCODE_CASE(I64LtU)
        WASM_OPCODE_CASE(I64GtS)
        WASM_OPCODE_CASE(I64GtU)
        WASM_OPCODE_CASE(I64LeS)
        WASM_OPCODE_CASE(I64LeU)
        WASM_OPCODE_CASE(I64GeS)
        WASM_OPCODE_CASE(I64GeU)
        WASM_OPCODE_CASE(F32Eq)
        WASM_OPCODE_CASE(F32Ne)
        WASM_OPCODE_CASE(F32Lt)
        WASM_OPCODE_CASE(F32Gt)
        WASM_OPCODE_CASE(F32Le)
        WASM_OPCODE_CASE(F32Ge)
        WASM_OPCODE_CASE(F64Eq)
        WASM_OPCODE_CASE(F64Ne)
        WASM_OPCODE_CASE(F64Lt)
        WASM_OPCODE_CASE(F64Gt)
        WASM_OPCODE_CASE(F64Le)
        WASM_OPCODE_CASE(F64Ge)
        WASM_OPCODE_CASE(I32Clz)
        WASM_OPCODE_CASE(I32Ctz)
        WASM_OPCODE_CASE(I32Popcnt)
        WASM_OPCODE_CASE(I32Add)
        WASM_OPCODE_CASE(I32Sub)
        WASM_OPCODE_CASE(I32Mul)
        WASM_OPCODE_CASE(I32DivS)
        WASM_OPCODE_CASE(I32DivU)
        WASM_OPCODE_CASE(I32RemS)
        WASM_OPCODE_CASE(I32RemU)
        WASM_OPCODE_CASE(I32And)
        WASM_OPCODE_CASE(I32Or)
        WASM_OPCODE_CASE(I32Xor)
        WASM_OPCODE_CASE(I32Shl)
        WASM_OPCODE_CASE(I32ShrS)
        WASM_OPCODE_CASE(I32ShrU)
        WASM_OPCODE_CASE(I32Rotl)
        WASM_OPCODE_CASE(I32Rotr)
        WASM_OPCODE_CASE(I64Clz)
        WASM_OPCODE_CASE(I64Ctz)
        WASM_OPCODE_CASE(I64Popcnt)
        WASM_OPCODE_CASE(I64Add)
        WASM_OPCODE_CASE(I64Sub)
        WASM_OPCODE_CASE(I64Mul)
        WASM_OPCODE_CASE(I64DivS)
        WASM_OPCODE_CASE(I64DivU)
        WASM_OPCODE_CASE(I64RemS)
        WASM_OPCODE_CASE(I64RemU)
        WASM_OPCODE_CASE(I64And)
        WASM_OPCODE_CASE(I64Or)
        WASM_OPCODE_CASE(I64Xor)
        WASM_OPCODE_CASE(I64Shl)
        WASM_OPCODE_CASE(I64ShrS)
        WASM_OPCODE_CASE(I64ShrU)
        WASM_OPCODE_CASE(I64Rotl)
        WASM_OPCODE_CASE(I64Rotr)
        WASM_OPCODE_CASE(F32Abs)
        WASM_OPCODE_CASE(F32Neg)
        WASM_OPCODE_CASE(F32Ceil)
        WASM_OPCODE_CASE(F32Floor)
        WASM_OPCODE_CASE(F32Trunc)
        WASM_OPCODE_CASE(F32Nearest)
        WASM_OPCODE_CASE(F32Add)
        WASM_OPCODE_CASE(F32Sub)
        WASM_OPCODE_CASE(F32Mul)
        WASM_OPCODE_CASE(F32Div)
        WASM_OPCODE_CASE(F32Min)
        WASM_OPCODE_CASE(F32Max)
        WASM_OPCODE_CASE(F32Copysign)
        WASM_OPCODE_CASE(F64Abs)
        WASM_OPCODE_CASE(F64Neg)
        WASM_OPCODE_CASE(F64Ceil)
        WASM_OPCODE_CASE(F64Floor)
        WASM_OPCODE_CASE(F64Trunc)
        WASM_OPCODE_CASE(F64Nearest)
        WASM_OPCODE_CASE(F64Add)
        WASM_OPCODE_CASE(F64Sub)
        WASM_OPCODE_CASE(F64Mul)
        WASM_OPCODE_CASE(F64Div)
        WASM_OPCODE_CASE(F64Min)
        WASM_OPCODE_CASE(F64Max)
        WASM_OPCODE_CASE(F64Copysign)
        WASM_OPCODE_CASE(I32WrapI64)
        WASM_OPCODE_CASE(I32TruncF32S)
        WASM_OPCODE_CASE(I32TruncF32U)
        WASM_OPCODE_CASE(I32TruncF64S)
        WASM_OPCODE_CASE(I32TruncF64U)
        WASM_OPCODE_CASE(I64ExtendI32S)
        WASM_OPCODE_CASE(I64ExtendI32U)
        WASM_OPCODE_CASE(I64TruncF32S)
        WASM_OPCODE_CASE(I64TruncF32U)
        WASM_OPCODE_CASE(I64TruncF64S)
        WASM_OPCODE_CASE(I64TruncF64U)
        WASM_OPCODE_CASE(F32ConvertI32S)
        WASM_OPCODE_CASE(F32ConvertI32U)
        WASM_OPCODE_CASE(F32ConvertI64S)
        WASM_OPCODE_CASE(F32ConvertI64U)
        WASM_OPCODE_CASE(F32DemoteF64)
        WASM_OPCODE_CASE(F64ConvertI32S)
        WASM_OPCODE_CASE(F64ConvertI32U)
        WASM_OPCODE_CASE(F64ConvertI64S)
        WASM_OPCODE_CASE(F64ConvertI64U)
        WASM_OPCODE_CASE(F64PromoteF32)
        WASM_OPCODE_CASE(I32ReinterpretF32)
        WASM_OPCODE_CASE(I64ReinterpretF64)
        WASM_OPCODE_CASE(F32ReinterpretI32)
        WASM_OPCODE_CASE(F64ReinterpretI64)
        WASM_OPCODE_CASE(I32Extend8S)
        WASM_OPCODE_CASE(I32Extend16S)
        WASM_OPCODE_CASE(I64Extend8S)
        WASM_OPCODE_CASE(I64Extend16S)
        WASM_OPCODE_CASE(I64Extend32S)
#undef WASM_OPCODE_CASE
    }
    return "Unknown";
}

namespace {

bool decodeBlockType(Reader& reader, BlockType& block_type) {
    std::int64_t raw = 0;
    if (!reader.readS64Leb128(raw)) {
        return false;
    }

    if (raw == -64) {
        block_type.kind = BlockType::Kind::Empty;
        return true;
    }

    switch (raw) {
    case -1:
        block_type.kind = BlockType::Kind::Value;
        block_type.value = Type::I32;
        return true;
    case -2:
        block_type.kind = BlockType::Kind::Value;
        block_type.value = Type::I64;
        return true;
    case -3:
        block_type.kind = BlockType::Kind::Value;
        block_type.value = Type::F32;
        return true;
    case -4:
        block_type.kind = BlockType::Kind::Value;
        block_type.value = Type::F64;
        return true;
    case -16:
        block_type.kind = BlockType::Kind::Value;
        block_type.value = Type::FuncRef;
        return true;
    case -17:
        block_type.kind = BlockType::Kind::Value;
        block_type.value = Type::ExternRef;
        return true;
    default:
        break;
    }

    if (raw >= 0 && raw <= static_cast<std::int64_t>(UINT32_MAX)) {
        block_type.kind = BlockType::Kind::TypeIndex;
        block_type.type_index = static_cast<std::uint32_t>(raw);
        return true;
    }

    reader.failAt(reader.position(), "invalid block type");
    return false;
}

bool decodeMemoryImmediate(Reader& reader, MemoryImmediate& immediate, bool has_memory_index) {
    if (!reader.readU32Leb128(immediate.alignment_log2) ||
        !reader.readU32Leb128(immediate.offset)) {
        return false;
    }
    if (has_memory_index && !reader.readU32Leb128(immediate.memory_index)) {
        return false;
    }
    return true;
}

} // namespace

bool InstructionDecoder::decode(Reader& reader, Instruction& instruction) {
    std::uint8_t opcode_byte = 0;
    if (!reader.readByte(opcode_byte)) {
        return false;
    }

    instruction = Instruction{};
    instruction.offset = reader.position() - 1;
    instruction.opcode = static_cast<Opcode>(opcode_byte);

    const Opcode opcode = instruction.opcode;
    switch (opcode) {
    case Opcode::Unreachable:
    case Opcode::Nop:
    case Opcode::Return:
    case Opcode::Else:
    case Opcode::End:
    case Opcode::Drop:
    case Opcode::Select:
    case Opcode::I32Eqz:
    case Opcode::I32Eq:
    case Opcode::I32Ne:
    case Opcode::I32LtS:
    case Opcode::I32LtU:
    case Opcode::I32GtS:
    case Opcode::I32GtU:
    case Opcode::I32LeS:
    case Opcode::I32LeU:
    case Opcode::I32GeS:
    case Opcode::I32GeU:
    case Opcode::I64Eqz:
    case Opcode::I64Eq:
    case Opcode::I64Ne:
    case Opcode::I64LtS:
    case Opcode::I64LtU:
    case Opcode::I64GtS:
    case Opcode::I64GtU:
    case Opcode::I64LeS:
    case Opcode::I64LeU:
    case Opcode::I64GeS:
    case Opcode::I64GeU:
    case Opcode::F32Eq:
    case Opcode::F32Ne:
    case Opcode::F32Lt:
    case Opcode::F32Gt:
    case Opcode::F32Le:
    case Opcode::F32Ge:
    case Opcode::F64Eq:
    case Opcode::F64Ne:
    case Opcode::F64Lt:
    case Opcode::F64Gt:
    case Opcode::F64Le:
    case Opcode::F64Ge:
    case Opcode::I32Clz:
    case Opcode::I32Ctz:
    case Opcode::I32Popcnt:
    case Opcode::I32Add:
    case Opcode::I32Sub:
    case Opcode::I32Mul:
    case Opcode::I32DivS:
    case Opcode::I32DivU:
    case Opcode::I32RemS:
    case Opcode::I32RemU:
    case Opcode::I32And:
    case Opcode::I32Or:
    case Opcode::I32Xor:
    case Opcode::I32Shl:
    case Opcode::I32ShrS:
    case Opcode::I32ShrU:
    case Opcode::I32Rotl:
    case Opcode::I32Rotr:
    case Opcode::I64Clz:
    case Opcode::I64Ctz:
    case Opcode::I64Popcnt:
    case Opcode::I64Add:
    case Opcode::I64Sub:
    case Opcode::I64Mul:
    case Opcode::I64DivS:
    case Opcode::I64DivU:
    case Opcode::I64RemS:
    case Opcode::I64RemU:
    case Opcode::I64And:
    case Opcode::I64Or:
    case Opcode::I64Xor:
    case Opcode::I64Shl:
    case Opcode::I64ShrS:
    case Opcode::I64ShrU:
    case Opcode::I64Rotl:
    case Opcode::I64Rotr:
    case Opcode::F32Abs:
    case Opcode::F32Neg:
    case Opcode::F32Ceil:
    case Opcode::F32Floor:
    case Opcode::F32Trunc:
    case Opcode::F32Nearest:
    case Opcode::F32Add:
    case Opcode::F32Sub:
    case Opcode::F32Mul:
    case Opcode::F32Div:
    case Opcode::F32Min:
    case Opcode::F32Max:
    case Opcode::F32Copysign:
    case Opcode::F64Abs:
    case Opcode::F64Neg:
    case Opcode::F64Ceil:
    case Opcode::F64Floor:
    case Opcode::F64Trunc:
    case Opcode::F64Nearest:
    case Opcode::F64Add:
    case Opcode::F64Sub:
    case Opcode::F64Mul:
    case Opcode::F64Div:
    case Opcode::F64Min:
    case Opcode::F64Max:
    case Opcode::F64Copysign:
    case Opcode::I32WrapI64:
    case Opcode::I32TruncF32S:
    case Opcode::I32TruncF32U:
    case Opcode::I32TruncF64S:
    case Opcode::I32TruncF64U:
    case Opcode::I64ExtendI32S:
    case Opcode::I64ExtendI32U:
    case Opcode::I64TruncF32S:
    case Opcode::I64TruncF32U:
    case Opcode::I64TruncF64S:
    case Opcode::I64TruncF64U:
    case Opcode::F32ConvertI32S:
    case Opcode::F32ConvertI32U:
    case Opcode::F32ConvertI64S:
    case Opcode::F32ConvertI64U:
    case Opcode::F32DemoteF64:
    case Opcode::F64ConvertI32S:
    case Opcode::F64ConvertI32U:
    case Opcode::F64ConvertI64S:
    case Opcode::F64ConvertI64U:
    case Opcode::F64PromoteF32:
    case Opcode::I32ReinterpretF32:
    case Opcode::I64ReinterpretF64:
    case Opcode::F32ReinterpretI32:
    case Opcode::F64ReinterpretI64:
    case Opcode::I32Extend8S:
    case Opcode::I32Extend16S:
    case Opcode::I64Extend8S:
    case Opcode::I64Extend16S:
    case Opcode::I64Extend32S:
        return reader.ok();

    case Opcode::Block:
    case Opcode::Loop:
    case Opcode::If:
        return decodeBlockType(reader, instruction.block_type);

    case Opcode::Br:
    case Opcode::BrIf:
    case Opcode::Call:
    case Opcode::LocalGet:
    case Opcode::LocalSet:
    case Opcode::LocalTee:
    case Opcode::GlobalGet:
    case Opcode::GlobalSet:
    case Opcode::TableGet:
    case Opcode::TableSet:
        return reader.readU32Leb128(instruction.index);

    case Opcode::BrTable: {
        std::uint32_t count = 0;
        if (!reader.readU32Leb128(count)) {
            return false;
        }
        instruction.branch_targets.reserve(count > 64 ? 64 : count);
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t target = 0;
            if (!reader.readU32Leb128(target)) {
                return false;
            }
            instruction.branch_targets.push_back(target);
        }
        return reader.readU32Leb128(instruction.default_target);
    }

    case Opcode::SelectTyped: {
        std::uint32_t count = 0;
        if (!reader.readU32Leb128(count)) {
            return false;
        }
        instruction.select_types.reserve(count > 4 ? 4 : count);
        for (std::uint32_t i = 0; i < count; ++i) {
            Type type = Type::Unknown;
            if (!readValueType(reader, type)) {
                return false;
            }
            instruction.select_types.push_back(type);
        }
        return reader.ok();
    }

    case Opcode::CallIndirect:
        return reader.readU32Leb128(instruction.index) &&
               reader.readU32Leb128(instruction.table_index);

    case Opcode::I32Load:
    case Opcode::I64Load:
    case Opcode::F32Load:
    case Opcode::F64Load:
    case Opcode::I32Load8S:
    case Opcode::I32Load8U:
    case Opcode::I32Load16S:
    case Opcode::I32Load16U:
    case Opcode::I64Load8S:
    case Opcode::I64Load8U:
    case Opcode::I64Load16S:
    case Opcode::I64Load16U:
    case Opcode::I64Load32S:
    case Opcode::I64Load32U:
    case Opcode::I32Store:
    case Opcode::I64Store:
    case Opcode::F32Store:
    case Opcode::F64Store:
    case Opcode::I32Store8:
    case Opcode::I32Store16:
    case Opcode::I64Store8:
    case Opcode::I64Store16:
    case Opcode::I64Store32:
        return decodeMemoryImmediate(reader, instruction.memory, false);

    case Opcode::MemorySize:
    case Opcode::MemoryGrow:
        return decodeMemoryImmediate(reader, instruction.memory, true);

    case Opcode::I32Const:
        return reader.readS32Leb128(instruction.i32_constant);

    case Opcode::I64Const:
        return reader.readS64Leb128(instruction.i64_constant);

    case Opcode::F32Const: {
        return reader.readFixedU32(instruction.f32_bits);
    }

    case Opcode::F64Const: {
        return reader.readFixedU64(instruction.f64_bits);
    }
    }

    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "unsupported opcode 0x%02X",
                  static_cast<unsigned>(opcode_byte));
    reader.failAt(instruction.offset, buffer);
    return false;
}

} // namespace wasmval
