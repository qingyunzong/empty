#include "wasmval/validator.hpp"

#include "wasmval/instruction.hpp"
#include "wasmval/reader.hpp"

#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace wasmval {

bool memoryAccessInBounds(std::uint64_t address,
                          std::uint32_t accessSize,
                          std::uint64_t memoryBytes) {
    if (accessSize == 0) {
        return true;
    }
    return address <= memoryBytes &&
           static_cast<std::uint64_t>(accessSize) <= memoryBytes - address;
}

namespace {

class LocalIndex {
public:
    LocalIndex(const FuncType& signature, const std::vector<Type>& declaredLocals)
        : signature_(signature), flat_locals_(&declaredLocals) {}

    LocalIndex(const FuncType& signature, const std::vector<LocalDecl>& declarations)
        : signature_(signature), declarations_(&declarations) {}

    bool lookup(std::uint32_t index, Type& type) const {
        if (index < signature_.params.size()) {
            type = signature_.params[static_cast<std::size_t>(index)];
            return true;
        }

        std::uint64_t local_index =
            static_cast<std::uint64_t>(index) - signature_.params.size();

        if (flat_locals_ != nullptr) {
            if (local_index < flat_locals_->size()) {
                type = (*flat_locals_)[static_cast<std::size_t>(local_index)];
                return true;
            }
            return false;
        }

        if (declarations_ != nullptr) {
            for (const LocalDecl& declaration : *declarations_) {
                if (local_index < static_cast<std::uint64_t>(declaration.count)) {
                    type = declaration.type;
                    return true;
                }
                local_index -= declaration.count;
            }
        }
        return false;
    }

private:
    const FuncType& signature_;
    const std::vector<Type>* flat_locals_ = nullptr;
    const std::vector<LocalDecl>* declarations_ = nullptr;
};

enum class FrameKind {
    Function,
    Block,
    Loop,
    If,
};

struct ControlFrame {
    FrameKind kind = FrameKind::Block;
    std::vector<Type> start_types;
    std::vector<Type> end_types;
    std::vector<Type> label_types;
    std::size_t height = 0;
    bool unreachable = false;
    bool else_seen = false;
};

struct MemoryOpInfo {
    Type type;
    std::uint32_t alignment_log2;
    bool is_load;
};

bool memoryOperationInfo(Opcode opcode, MemoryOpInfo& info) {
    switch (opcode) {
    case Opcode::I32Load: info = {Type::I32, 2, true}; return true;
    case Opcode::I64Load: info = {Type::I64, 3, true}; return true;
    case Opcode::F32Load: info = {Type::F32, 2, true}; return true;
    case Opcode::F64Load: info = {Type::F64, 3, true}; return true;
    case Opcode::I32Load8S:
    case Opcode::I32Load8U: info = {Type::I32, 0, true}; return true;
    case Opcode::I32Load16S:
    case Opcode::I32Load16U: info = {Type::I32, 1, true}; return true;
    case Opcode::I64Load8S:
    case Opcode::I64Load8U: info = {Type::I64, 0, true}; return true;
    case Opcode::I64Load16S:
    case Opcode::I64Load16U: info = {Type::I64, 1, true}; return true;
    case Opcode::I64Load32S:
    case Opcode::I64Load32U: info = {Type::I64, 2, true}; return true;
    case Opcode::I32Store: info = {Type::I32, 2, false}; return true;
    case Opcode::I64Store: info = {Type::I64, 3, false}; return true;
    case Opcode::F32Store: info = {Type::F32, 2, false}; return true;
    case Opcode::F64Store: info = {Type::F64, 3, false}; return true;
    case Opcode::I32Store8: info = {Type::I32, 0, false}; return true;
    case Opcode::I32Store16: info = {Type::I32, 1, false}; return true;
    case Opcode::I64Store8: info = {Type::I64, 0, false}; return true;
    case Opcode::I64Store16: info = {Type::I64, 1, false}; return true;
    case Opcode::I64Store32: info = {Type::I64, 2, false}; return true;
    default: return false;
    }
}

class Checker {
public:
    Checker(const FuncType& signature, const ModuleContext& module,
            const LocalIndex& locals)
        : signature_(signature), module_(module), locals_(locals) {
        ControlFrame function_frame;
        function_frame.kind = FrameKind::Function;
        function_frame.start_types = signature_.params;
        function_frame.end_types = signature_.results;
        function_frame.label_types = signature_.results;
        function_frame.height = 0;
        controls_.push_back(std::move(function_frame));
    }

    ValidationReport run(ByteView code) {
        Reader reader(code);
        InstructionDecoder decoder;
        Instruction instruction;

        while (reader.ok() && !finished_) {
            if (!decoder.decode(reader, instruction)) {
                report_.valid = false;
                report_.offset = reader.errorOffset();
                report_.message = reader.error();
                return report_;
            }

            current_offset_ = instruction.offset;
            handleInstruction(instruction);
            if (failed_) {
                return report_;
            }
        }

        if (failed_) {
            return report_;
        }
        if (!finished_) {
            fail("missing final end opcode");
            return report_;
        }
        if (reader.remaining() != 0) {
            failAt(reader.position(), "trailing bytes after function end");
            return report_;
        }

        report_.valid = true;
        return report_;
    }

private:
    void fail(const std::string& message) {
        failAt(current_offset_, message);
    }

    void failAt(std::size_t offset, const std::string& message) {
        if (!failed_) {
            failed_ = true;
            report_.valid = false;
            report_.offset = offset;
            report_.message = message;
        }
    }

    ControlFrame& currentFrame() {
        return controls_.back();
    }

    ControlFrame& targetFrame(std::uint32_t depth) {
        return controls_[controls_.size() - static_cast<std::size_t>(depth) - 1];
    }

    bool checkLabelDepth(std::uint32_t depth) {
        if (static_cast<std::size_t>(depth) >= controls_.size()) {
            fail("branch label depth is out of range");
            return false;
        }
        return true;
    }

    bool popOpd(Type expected, Type& actual) {
        ControlFrame& frame = currentFrame();

        if (values_.size() > frame.height) {
            actual = values_.back();
            values_.pop_back();

            if (actual != Type::Unknown && expected != Type::Unknown &&
                actual != expected) {
                fail(std::string("type mismatch: expected ") +
                     typeName(expected) + " but got " + typeName(actual));
                return false;
            }
            return true;
        }

        if (frame.unreachable) {
            actual = Type::Unknown;
            return true;
        }

        fail(std::string("stack underflow: expected ") + typeName(expected));
        return false;
    }

    bool popTypes(const std::vector<Type>& expected) {
        for (auto it = expected.rbegin(); it != expected.rend(); ++it) {
            Type actual = Type::Unknown;
            if (!popOpd(*it, actual)) {
                return false;
            }
        }
        return true;
    }

    void pushOpd(Type type) {
        values_.push_back(type);
    }

    void pushTypes(const std::vector<Type>& types) {
        for (Type type : types) {
            pushOpd(type);
        }
    }

    void markUnreachable() {
        ControlFrame& frame = currentFrame();
        values_.resize(frame.height);
        frame.unreachable = true;
    }

    const FuncType* resolveBlockType(const BlockType& block_type) {
        static const FuncType empty_type;

        if (block_type.kind == BlockType::Kind::Empty) {
            return &empty_type;
        }
        if (block_type.kind == BlockType::Kind::Value) {
            value_block_type_ = FuncType{};
            value_block_type_.results.push_back(block_type.value);
            return &value_block_type_;
        }

        if (block_type.type_index >= module_.types.size()) {
            fail("unknown block type index");
            return nullptr;
        }
        return &module_.types[block_type.type_index];
    }

    bool beginControl(const Instruction& instruction, FrameKind kind) {
        const FuncType* block_type = resolveBlockType(instruction.block_type);
        if (block_type == nullptr) {
            return false;
        }

        if (kind == FrameKind::If) {
            Type condition = Type::Unknown;
            if (!popOpd(Type::I32, condition)) {
                return false;
            }
        }

        if (!popTypes(block_type->params)) {
            return false;
        }

        const std::size_t height = values_.size();
        ControlFrame frame;
        frame.kind = kind;
        frame.start_types = block_type->params;
        frame.end_types = block_type->results;
        frame.label_types =
            (kind == FrameKind::Loop ? block_type->params : block_type->results);
        frame.height = height;
        controls_.push_back(std::move(frame));
        pushTypes(block_type->params);
        return true;
    }

    bool handleElse() {
        ControlFrame& frame = currentFrame();
        if (frame.kind != FrameKind::If) {
            fail("else opcode is not paired with if");
            return false;
        }
        if (frame.else_seen) {
            fail("duplicate else opcode");
            return false;
        }

        if (!popTypes(frame.end_types)) {
            return false;
        }
        if (values_.size() != frame.height) {
            fail("then branch leaves values outside its block signature");
            return false;
        }

        frame.else_seen = true;
        frame.unreachable = false;
        values_.resize(frame.height);
        pushTypes(frame.start_types);
        return true;
    }

    bool handleEnd() {
        ControlFrame& frame = currentFrame();

        if (frame.kind == FrameKind::Function) {
            if (!popTypes(frame.end_types)) {
                return false;
            }
            if (values_.size() != frame.height) {
                fail("function result stack does not exactly match its signature");
                return false;
            }
            controls_.pop_back();
            finished_ = true;
            return true;
        }

        if (frame.kind == FrameKind::If && !frame.else_seen &&
            frame.start_types != frame.end_types) {
            fail("if without else requires identical parameter and result types");
            return false;
        }

        if (!popTypes(frame.end_types)) {
            return false;
        }
        if (values_.size() != frame.height) {
            fail("control frame end stack does not match its block signature");
            return false;
        }

        std::vector<Type> results = frame.end_types;
        controls_.pop_back();
        pushTypes(results);
        return true;
    }

    bool handleBr(const Instruction& instruction) {
        if (!checkLabelDepth(instruction.index)) {
            return false;
        }
        const std::vector<Type> label_types = targetFrame(instruction.index).label_types;
        if (!popTypes(label_types)) {
            return false;
        }
        markUnreachable();
        return true;
    }

    bool handleBrIf(const Instruction& instruction) {
        if (!checkLabelDepth(instruction.index)) {
            return false;
        }
        const std::vector<Type> label_types = targetFrame(instruction.index).label_types;

        Type condition = Type::Unknown;
        if (!popOpd(Type::I32, condition)) {
            return false;
        }
        if (!popTypes(label_types)) {
            return false;
        }
        pushTypes(label_types);
        return true;
    }

    bool handleBrTable(const Instruction& instruction) {
        if (!checkLabelDepth(instruction.default_target)) {
            return false;
        }
        const std::vector<Type>& expected =
            targetFrame(instruction.default_target).label_types;

        for (std::uint32_t target : instruction.branch_targets) {
            if (!checkLabelDepth(target)) {
                return false;
            }
            if (targetFrame(target).label_types != expected) {
                fail("br_table targets must share identical label types");
                return false;
            }
        }

        Type index = Type::Unknown;
        if (!popOpd(Type::I32, index)) {
            return false;
        }
        if (!popTypes(expected)) {
            return false;
        }
        markUnreachable();
        return true;
    }

    bool handleReturn() {
        if (!popTypes(signature_.results)) {
            return false;
        }
        markUnreachable();
        return true;
    }

    bool handleVariable(const Instruction& instruction) {
        Type type = Type::Unknown;

        if (instruction.opcode == Opcode::LocalGet ||
            instruction.opcode == Opcode::LocalSet ||
            instruction.opcode == Opcode::LocalTee) {
            if (!locals_.lookup(instruction.index, type)) {
                fail("unknown local index");
                return false;
            }

            if (instruction.opcode == Opcode::LocalGet) {
                pushOpd(type);
                return true;
            }

            Type actual = Type::Unknown;
            if (!popOpd(type, actual)) {
                return false;
            }
            if (instruction.opcode == Opcode::LocalTee) {
                pushOpd(type);
            }
            return true;
        }

        if (instruction.index >= module_.globals.size()) {
            fail("unknown global index");
            return false;
        }
        const GlobalType& global = module_.globals[instruction.index];

        if (instruction.opcode == Opcode::GlobalGet) {
            pushOpd(global.type);
            return true;
        }

        if (!global.isMutable) {
            fail("cannot set an immutable global");
            return false;
        }
        Type actual = Type::Unknown;
        return popOpd(global.type, actual);
    }

    bool handleTable(const Instruction& instruction) {
        if (instruction.index >= module_.tables.size()) {
            fail("unknown table index");
            return false;
        }
        const TableType& table = module_.tables[instruction.index];

        if (instruction.opcode == Opcode::TableGet) {
            Type index = Type::Unknown;
            if (!popOpd(Type::I32, index)) {
                return false;
            }
            pushOpd(table.element);
            return true;
        }

        Type value = Type::Unknown;
        if (!popOpd(table.element, value)) {
            return false;
        }
        Type index = Type::Unknown;
        return popOpd(Type::I32, index);
    }

    bool handleCall(const Instruction& instruction) {
        if (instruction.opcode == Opcode::Call) {
            if (instruction.index >= module_.functions.size()) {
                fail("unknown function index");
                return false;
            }
            const FuncType& callee = module_.functions[instruction.index];
            if (!popTypes(callee.params)) {
                return false;
            }
            pushTypes(callee.results);
            return true;
        }

        if (instruction.index >= module_.types.size()) {
            fail("unknown call_indirect type index");
            return false;
        }
        const FuncType& callee = module_.types[instruction.index];

        if (instruction.table_index >= module_.tables.size()) {
            fail("unknown table index");
            return false;
        }
        if (module_.tables[instruction.table_index].element != Type::FuncRef) {
            fail("call_indirect requires a funcref table");
            return false;
        }

        Type table_index = Type::Unknown;
        if (!popOpd(Type::I32, table_index)) {
            return false;
        }
        if (!popTypes(callee.params)) {
            return false;
        }
        pushTypes(callee.results);
        return true;
    }

    bool handleMemory(const Instruction& instruction) {
        MemoryOpInfo info{};
        if (memoryOperationInfo(instruction.opcode, info)) {
            if (module_.memories.empty()) {
                fail("memory instruction requires a linear memory");
                return false;
            }
            if (instruction.memory.memory_index >= module_.memories.size()) {
                fail("unknown memory index");
                return false;
            }
            if (instruction.memory.alignment_log2 > info.alignment_log2) {
                fail("memory alignment hint exceeds the natural alignment");
                return false;
            }

            if (info.is_load) {
                Type address = Type::Unknown;
                if (!popOpd(Type::I32, address)) {
                    return false;
                }
                pushOpd(info.type);
            } else {
                Type value = Type::Unknown;
                if (!popOpd(info.type, value)) {
                    return false;
                }
                Type address = Type::Unknown;
                if (!popOpd(Type::I32, address)) {
                    return false;
                }
            }
            return true;
        }

        if (instruction.opcode == Opcode::MemorySize ||
            instruction.opcode == Opcode::MemoryGrow) {
            if (instruction.memory.memory_index >= module_.memories.size()) {
                fail("unknown memory index");
                return false;
            }
            if (instruction.opcode == Opcode::MemorySize) {
                pushOpd(Type::I32);
                return true;
            }

            Type delta = Type::Unknown;
            if (!popOpd(Type::I32, delta)) {
                return false;
            }
            pushOpd(Type::I32);
            return true;
        }

        fail("unknown memory instruction");
        return false;
    }

    bool popBinary(Type type) {
        Type first = Type::Unknown;
        Type second = Type::Unknown;
        return popOpd(type, second) && popOpd(type, first);
    }

    bool popUnary(Type type) {
        Type value = Type::Unknown;
        return popOpd(type, value);
    }

    bool handleNumeric(Opcode opcode) {
        Type actual = Type::Unknown;

        switch (opcode) {
        case Opcode::I32Eqz:
            if (!popUnary(Type::I32)) return false;
            pushOpd(Type::I32);
            return true;
        case Opcode::I64Eqz:
            if (!popUnary(Type::I64)) return false;
            pushOpd(Type::I32);
            return true;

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
            if (!popBinary(Type::I32)) return false;
            pushOpd(Type::I32);
            return true;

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
            if (!popBinary(Type::I64)) return false;
            pushOpd(Type::I32);
            return true;

        case Opcode::F32Eq:
        case Opcode::F32Ne:
        case Opcode::F32Lt:
        case Opcode::F32Gt:
        case Opcode::F32Le:
        case Opcode::F32Ge:
            if (!popBinary(Type::F32)) return false;
            pushOpd(Type::I32);
            return true;

        case Opcode::F64Eq:
        case Opcode::F64Ne:
        case Opcode::F64Lt:
        case Opcode::F64Gt:
        case Opcode::F64Le:
        case Opcode::F64Ge:
            if (!popBinary(Type::F64)) return false;
            pushOpd(Type::I32);
            return true;

        case Opcode::I32Clz:
        case Opcode::I32Ctz:
        case Opcode::I32Popcnt:
            if (!popUnary(Type::I32)) return false;
            pushOpd(Type::I32);
            return true;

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
            if (!popBinary(Type::I32)) return false;
            pushOpd(Type::I32);
            return true;

        case Opcode::I64Clz:
        case Opcode::I64Ctz:
        case Opcode::I64Popcnt:
            if (!popUnary(Type::I64)) return false;
            pushOpd(Type::I64);
            return true;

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
            if (!popBinary(Type::I64)) return false;
            pushOpd(Type::I64);
            return true;

        case Opcode::F32Abs:
        case Opcode::F32Neg:
        case Opcode::F32Ceil:
        case Opcode::F32Floor:
        case Opcode::F32Trunc:
        case Opcode::F32Nearest:
            if (!popUnary(Type::F32)) return false;
            pushOpd(Type::F32);
            return true;

        case Opcode::F32Add:
        case Opcode::F32Sub:
        case Opcode::F32Mul:
        case Opcode::F32Div:
        case Opcode::F32Min:
        case Opcode::F32Max:
        case Opcode::F32Copysign:
            if (!popBinary(Type::F32)) return false;
            pushOpd(Type::F32);
            return true;

        case Opcode::F64Abs:
        case Opcode::F64Neg:
        case Opcode::F64Ceil:
        case Opcode::F64Floor:
        case Opcode::F64Trunc:
        case Opcode::F64Nearest:
            if (!popUnary(Type::F64)) return false;
            pushOpd(Type::F64);
            return true;

        case Opcode::F64Add:
        case Opcode::F64Sub:
        case Opcode::F64Mul:
        case Opcode::F64Div:
        case Opcode::F64Min:
        case Opcode::F64Max:
        case Opcode::F64Copysign:
            if (!popBinary(Type::F64)) return false;
            pushOpd(Type::F64);
            return true;

        case Opcode::I32WrapI64:
            if (!popUnary(Type::I64)) return false;
            pushOpd(Type::I32);
            return true;
        case Opcode::I32TruncF32S:
        case Opcode::I32TruncF32U:
            if (!popUnary(Type::F32)) return false;
            pushOpd(Type::I32);
            return true;
        case Opcode::I32TruncF64S:
        case Opcode::I32TruncF64U:
            if (!popUnary(Type::F64)) return false;
            pushOpd(Type::I32);
            return true;
        case Opcode::I64ExtendI32S:
        case Opcode::I64ExtendI32U:
            if (!popUnary(Type::I32)) return false;
            pushOpd(Type::I64);
            return true;
        case Opcode::I64TruncF32S:
        case Opcode::I64TruncF32U:
            if (!popUnary(Type::F32)) return false;
            pushOpd(Type::I64);
            return true;
        case Opcode::I64TruncF64S:
        case Opcode::I64TruncF64U:
            if (!popUnary(Type::F64)) return false;
            pushOpd(Type::I64);
            return true;
        case Opcode::F32ConvertI32S:
        case Opcode::F32ConvertI32U:
            if (!popUnary(Type::I32)) return false;
            pushOpd(Type::F32);
            return true;
        case Opcode::F32ConvertI64S:
        case Opcode::F32ConvertI64U:
            if (!popUnary(Type::I64)) return false;
            pushOpd(Type::F32);
            return true;
        case Opcode::F32DemoteF64:
            if (!popUnary(Type::F64)) return false;
            pushOpd(Type::F32);
            return true;
        case Opcode::F64ConvertI32S:
        case Opcode::F64ConvertI32U:
            if (!popUnary(Type::I32)) return false;
            pushOpd(Type::F64);
            return true;
        case Opcode::F64ConvertI64S:
        case Opcode::F64ConvertI64U:
            if (!popUnary(Type::I64)) return false;
            pushOpd(Type::F64);
            return true;
        case Opcode::F64PromoteF32:
            if (!popUnary(Type::F32)) return false;
            pushOpd(Type::F64);
            return true;
        case Opcode::I32ReinterpretF32:
            if (!popUnary(Type::F32)) return false;
            pushOpd(Type::I32);
            return true;
        case Opcode::I64ReinterpretF64:
            if (!popUnary(Type::F64)) return false;
            pushOpd(Type::I64);
            return true;
        case Opcode::F32ReinterpretI32:
            if (!popUnary(Type::I32)) return false;
            pushOpd(Type::F32);
            return true;
        case Opcode::F64ReinterpretI64:
            if (!popUnary(Type::I64)) return false;
            pushOpd(Type::F64);
            return true;

        case Opcode::I32Extend8S:
        case Opcode::I32Extend16S:
            if (!popUnary(Type::I32)) return false;
            pushOpd(Type::I32);
            return true;
        case Opcode::I64Extend8S:
        case Opcode::I64Extend16S:
        case Opcode::I64Extend32S:
            if (!popUnary(Type::I64)) return false;
            pushOpd(Type::I64);
            return true;

        default:
            (void)actual;
            fail("unsupported numeric instruction");
            return false;
        }
    }

    void handleInstruction(const Instruction& instruction) {
        switch (instruction.opcode) {
        case Opcode::Unreachable:
            markUnreachable();
            return;
        case Opcode::Nop:
            return;

        case Opcode::Block:
            (void)beginControl(instruction, FrameKind::Block);
            return;
        case Opcode::Loop:
            (void)beginControl(instruction, FrameKind::Loop);
            return;
        case Opcode::If:
            (void)beginControl(instruction, FrameKind::If);
            return;
        case Opcode::Else:
            (void)handleElse();
            return;
        case Opcode::End:
            (void)handleEnd();
            return;
        case Opcode::Br:
            (void)handleBr(instruction);
            return;
        case Opcode::BrIf:
            (void)handleBrIf(instruction);
            return;
        case Opcode::BrTable:
            (void)handleBrTable(instruction);
            return;
        case Opcode::Return:
            (void)handleReturn();
            return;
        case Opcode::Call:
        case Opcode::CallIndirect:
            (void)handleCall(instruction);
            return;

        case Opcode::Drop: {
            Type value = Type::Unknown;
            (void)popOpd(Type::Unknown, value);
            return;
        }
        case Opcode::Select: {
            Type condition = Type::Unknown;
            Type second = Type::Unknown;
            Type first = Type::Unknown;
            if (!popOpd(Type::I32, condition) ||
                !popOpd(Type::Unknown, second) ||
                !popOpd(Type::Unknown, first)) {
                return;
            }

            Type result = Type::Unknown;
            if (first == Type::Unknown) {
                result = second;
            } else if (second == Type::Unknown) {
                result = first;
            } else if (first != second) {
                fail("select operands must have the same type");
                return;
            } else {
                result = first;
            }
            pushOpd(result);
            return;
        }
        case Opcode::SelectTyped: {
            if (instruction.select_types.size() != 1) {
                fail("typed select requires exactly one type immediate");
                return;
            }
            const Type selected_type = instruction.select_types.front();
            Type condition = Type::Unknown;
            Type second = Type::Unknown;
            Type first = Type::Unknown;
            if (!popOpd(Type::I32, condition) ||
                !popOpd(selected_type, second) ||
                !popOpd(selected_type, first)) {
                return;
            }
            pushOpd(selected_type);
            return;
        }

        case Opcode::LocalGet:
        case Opcode::LocalSet:
        case Opcode::LocalTee:
        case Opcode::GlobalGet:
        case Opcode::GlobalSet:
            (void)handleVariable(instruction);
            return;

        case Opcode::TableGet:
        case Opcode::TableSet:
            (void)handleTable(instruction);
            return;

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
        case Opcode::MemorySize:
        case Opcode::MemoryGrow:
            (void)handleMemory(instruction);
            return;

        case Opcode::I32Const:
            pushOpd(Type::I32);
            return;
        case Opcode::I64Const:
            pushOpd(Type::I64);
            return;
        case Opcode::F32Const:
            pushOpd(Type::F32);
            return;
        case Opcode::F64Const:
            pushOpd(Type::F64);
            return;

        default:
            (void)handleNumeric(instruction.opcode);
            return;
        }
    }

    ValidationReport report_;
    bool failed_ = false;
    bool finished_ = false;
    std::size_t current_offset_ = 0;
    const FuncType& signature_;
    const ModuleContext& module_;
    const LocalIndex& locals_;
    std::vector<Type> values_;
    std::vector<ControlFrame> controls_;
    FuncType value_block_type_;
};

ValidationReport reportFromReader(const Reader& reader) {
    ValidationReport report;
    report.valid = false;
    report.offset = reader.errorOffset();
    report.message = reader.error();
    return report;
}

} // namespace

std::uint32_t naturalMemoryAlignmentLog2(Opcode opcode) {
    MemoryOpInfo info{};
    return memoryOperationInfo(opcode, info) ? info.alignment_log2 : 0;
}

ValidationReport validateInstructions(
    ByteView code,
    const FuncType& signature,
    const std::vector<Type>& declaredLocals,
    const ModuleContext& module) {
    const LocalIndex local_index(signature, declaredLocals);
    Checker checker(signature, module, local_index);
    return checker.run(code);
}

ValidationReport validateFunctionBody(
    ByteView body,
    const FuncType& signature,
    const ModuleContext& module) {
    Reader reader(body);

    std::uint32_t declaration_count = 0;
    if (!reader.readU32Leb128(declaration_count)) {
        return reportFromReader(reader);
    }

    std::vector<LocalDecl> declarations;
    for (std::uint32_t i = 0; i < declaration_count; ++i) {
        std::uint32_t count = 0;
        Type type = Type::Unknown;
        if (!reader.readU32Leb128(count) || !readValueType(reader, type)) {
            return reportFromReader(reader);
        }
        declarations.push_back(LocalDecl{count, type});
    }

    const ByteView code = reader.remainingView();
    const LocalIndex local_index(signature, declarations);
    Checker checker(signature, module, local_index);
    return checker.run(code);
}

} // namespace wasmval
