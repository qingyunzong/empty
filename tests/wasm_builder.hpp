#pragma once

#include "wasmval/opcode.hpp"
#include "wasmval/types.hpp"

#include <cstdint>
#include <initializer_list>
#include <vector>

namespace wasmval_test {

inline void appendUleb128(std::vector<std::uint8_t>& output, std::uint32_t value) {
    do {
        std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7Fu);
        value >>= 7;
        if (value != 0) {
            byte = static_cast<std::uint8_t>(byte | 0x80u);
        }
        output.push_back(byte);
    } while (value != 0);
}

inline void appendSleb128(std::vector<std::uint8_t>& output, std::int64_t value) {
    while (true) {
        std::uint8_t byte =
            static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) & 0x7Fu);
        value >>= 7;
        const bool sign_bit = (byte & 0x40u) != 0;

        if ((value == 0 && !sign_bit) || (value == -1 && sign_bit)) {
            output.push_back(byte);
            return;
        }
        output.push_back(static_cast<std::uint8_t>(byte | 0x80u));
    }
}

class CodeBuilder {
public:
    CodeBuilder& byte(std::uint8_t value) {
        code_.push_back(value);
        return *this;
    }

    CodeBuilder& bytes(std::initializer_list<std::uint8_t> values) {
        code_.insert(code_.end(), values.begin(), values.end());
        return *this;
    }

    CodeBuilder& op(wasmval::Opcode opcode) {
        return byte(static_cast<std::uint8_t>(opcode));
    }

    CodeBuilder& u32(std::uint32_t value) {
        appendUleb128(code_, value);
        return *this;
    }

    CodeBuilder& s32(std::int32_t value) {
        appendSleb128(code_, value);
        return *this;
    }

    CodeBuilder& s64(std::int64_t value) {
        appendSleb128(code_, value);
        return *this;
    }

    CodeBuilder& blockEmpty() {
        op(wasmval::Opcode::Block);
        return byte(0x40);
    }

    CodeBuilder& blockValue(wasmval::Type type) {
        op(wasmval::Opcode::Block);
        return byte(static_cast<std::uint8_t>(type));
    }

    CodeBuilder& blockType(std::uint32_t type_index) {
        op(wasmval::Opcode::Block);
        return u32(type_index);
    }

    CodeBuilder& loopEmpty() {
        op(wasmval::Opcode::Loop);
        return byte(0x40);
    }

    CodeBuilder& loopValue(wasmval::Type type) {
        op(wasmval::Opcode::Loop);
        return byte(static_cast<std::uint8_t>(type));
    }

    CodeBuilder& loopType(std::uint32_t type_index) {
        op(wasmval::Opcode::Loop);
        return u32(type_index);
    }

    CodeBuilder& ifEmpty() {
        op(wasmval::Opcode::If);
        return byte(0x40);
    }

    CodeBuilder& ifValue(wasmval::Type type) {
        op(wasmval::Opcode::If);
        return byte(static_cast<std::uint8_t>(type));
    }

    CodeBuilder& ifType(std::uint32_t type_index) {
        op(wasmval::Opcode::If);
        return u32(type_index);
    }

    CodeBuilder& elseOp() {
        return op(wasmval::Opcode::Else);
    }

    CodeBuilder& end() {
        return op(wasmval::Opcode::End);
    }

    CodeBuilder& br(std::uint32_t depth) {
        return op(wasmval::Opcode::Br).u32(depth);
    }

    CodeBuilder& brIf(std::uint32_t depth) {
        return op(wasmval::Opcode::BrIf).u32(depth);
    }

    CodeBuilder& brTable(const std::vector<std::uint32_t>& targets,
                         std::uint32_t default_target) {
        op(wasmval::Opcode::BrTable).u32(static_cast<std::uint32_t>(targets.size()));
        for (std::uint32_t target : targets) {
            u32(target);
        }
        return u32(default_target);
    }

    CodeBuilder& call(std::uint32_t function_index) {
        return op(wasmval::Opcode::Call).u32(function_index);
    }

    CodeBuilder& callIndirect(std::uint32_t type_index,
                              std::uint32_t table_index = 0) {
        return op(wasmval::Opcode::CallIndirect)
            .u32(type_index)
            .u32(table_index);
    }

    CodeBuilder& localGet(std::uint32_t index) {
        return op(wasmval::Opcode::LocalGet).u32(index);
    }

    CodeBuilder& localSet(std::uint32_t index) {
        return op(wasmval::Opcode::LocalSet).u32(index);
    }

    CodeBuilder& localTee(std::uint32_t index) {
        return op(wasmval::Opcode::LocalTee).u32(index);
    }

    CodeBuilder& globalGet(std::uint32_t index) {
        return op(wasmval::Opcode::GlobalGet).u32(index);
    }

    CodeBuilder& globalSet(std::uint32_t index) {
        return op(wasmval::Opcode::GlobalSet).u32(index);
    }

    CodeBuilder& memoryOp(wasmval::Opcode opcode,
                          std::uint32_t alignment_log2,
                          std::uint32_t offset = 0) {
        return op(opcode).u32(alignment_log2).u32(offset);
    }

    const std::vector<std::uint8_t>& data() const {
        return code_;
    }

    std::vector<std::uint8_t>& mutableData() {
        return code_;
    }

private:
    std::vector<std::uint8_t> code_;
};

} // namespace wasmval_test
