#pragma once

#include "lineflow/lineflow.hpp"

#include <array>
#include <cstring>
#include <span>
#include <vector>

namespace lineflow {

class LineStreamWriter {
public:
    LineStreamWriter() = default;

    void write_header(uint8_t address_size = 8,
                      uint8_t min_instruction_length = 1,
                      int8_t line_base = 0,
                      uint8_t line_range = 1,
                      uint8_t default_is_stmt = 1,
                      uint8_t flags = 0) {
        address_size_ = address_size;
        min_instruction_length_ = min_instruction_length;
        line_base_ = line_base;
        line_range_ = line_range;

        emit_byte(kMagic0);
        emit_byte(kMagic1);
        emit_byte(kMagic2);
        emit_byte(kMagic3);
        emit_byte(static_cast<uint8_t>(kFormatVersion));
        emit_byte(address_size);
        emit_byte(min_instruction_length);
        emit_byte(static_cast<uint8_t>(line_base));
        emit_byte(line_range);
        emit_byte(kOpcodeBase);
        emit_byte(default_is_stmt);
        emit_byte(flags);
        emit_u32_le(0);
    }

    void emit_byte(uint8_t value) {
        bytes_.push_back(static_cast<std::byte>(value));
    }

    void emit_u16_le(uint16_t value) {
        emit_byte(static_cast<uint8_t>(value & 0x00ffU));
        emit_byte(static_cast<uint8_t>((value >> 8) & 0x00ffU));
    }

    void emit_u32_le(uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) {
            emit_byte(static_cast<uint8_t>((value >> shift) & 0xffU));
        }
    }

    void emit_u64_le(uint64_t value, uint8_t size) {
        for (uint8_t index = 0; index < size; ++index) {
            emit_byte(static_cast<uint8_t>((value >> (index * 8U)) & 0xffU));
        }
    }

    void write_uleb128(uint64_t value) {
        while (true) {
            uint8_t byte = static_cast<uint8_t>(value & 0x7fU);
            value >>= 7;
            if (value != 0) {
                emit_byte(static_cast<uint8_t>(byte | 0x80U));
            } else {
                emit_byte(byte);
                return;
            }
        }
    }

    void write_sleb128(int64_t value) {
        int64_t remaining = value;
        while (true) {
            const uint8_t byte =
                static_cast<uint8_t>(static_cast<uint64_t>(remaining) & 0x7fU);
            remaining >>= 7;
            const bool sign_bit = (byte & 0x40U) != 0;
            if ((remaining == 0 && !sign_bit) || (remaining == -1 && sign_bit)) {
                emit_byte(byte);
                return;
            }
            emit_byte(static_cast<uint8_t>(byte | 0x80U));
        }
    }

    void write_raw(std::span<const std::byte> bytes) {
        bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
    }

    void copy_row() { emit_byte(1); }

    void advance_pc_units(uint64_t units) {
        emit_byte(2);
        write_uleb128(units);
    }

    void advance_line(int64_t delta) {
        emit_byte(3);
        write_sleb128(delta);
    }

    void set_file(uint32_t file) {
        emit_byte(4);
        write_uleb128(file);
    }

    void set_column(uint32_t column) {
        emit_byte(5);
        write_uleb128(column);
    }

    void negate_statement() { emit_byte(6); }
    void set_basic_block() { emit_byte(7); }
    void const_add_pc() { emit_byte(8); }

    void fixed_advance_pc(uint16_t units) {
        emit_byte(9);
        emit_u16_le(units);
    }

    void set_prologue_end() { emit_byte(10); }
    void set_epilogue_begin() { emit_byte(11); }

    void set_isa(uint32_t isa) {
        emit_byte(12);
        write_uleb128(isa);
    }

    [[nodiscard]] bool emit_special(uint64_t address_units, int line_delta) {
        if (line_range_ == 0) {
            return false;
        }
        const int line_remainder = line_delta - static_cast<int>(line_base_);
        if (line_remainder < 0 ||
            static_cast<uint8_t>(line_remainder) >= line_range_) {
            return false;
        }
        const uint64_t max_address_units =
            static_cast<uint64_t>(255U - kOpcodeBase) / line_range_;
        if (address_units > max_address_units) {
            return false;
        }
        const uint64_t adjusted =
            address_units * static_cast<uint64_t>(line_range_) +
            static_cast<uint64_t>(line_remainder);
        if (adjusted > static_cast<uint64_t>(255U - kOpcodeBase)) {
            return false;
        }
        emit_byte(static_cast<uint8_t>(kOpcodeBase + adjusted));
        return true;
    }

    void write_extended(uint8_t extended_op, std::span<const uint8_t> payload) {
        emit_byte(0);
        write_uleb128(static_cast<uint64_t>(payload.size()) + 1U);
        emit_byte(extended_op);
        for (uint8_t byte : payload) {
            emit_byte(byte);
        }
    }

    void set_address(uint64_t address, uint8_t address_size = 8) {
        std::array<uint8_t, 8> payload{};
        for (uint8_t index = 0; index < address_size && index < payload.size(); ++index) {
            payload[index] = static_cast<uint8_t>((address >> (index * 8U)) & 0xffU);
        }
        write_extended(2, std::span<const uint8_t>(payload.data(), address_size));
    }

    void set_discriminator(uint32_t discriminator) {
        LineStreamWriter operand;
        operand.write_uleb128(discriminator);
        std::vector<uint8_t> payload;
        for (std::byte byte : operand.view()) {
            payload.push_back(static_cast<uint8_t>(byte));
        }
        write_extended(4, payload);
    }

    void end_sequence() { write_extended(1, {}); }

    [[nodiscard]] std::span<const std::byte> view() const noexcept {
        return std::span<const std::byte>(bytes_.data(), bytes_.size());
    }

    [[nodiscard]] std::vector<std::byte> take() noexcept {
        return std::move(bytes_);
    }

    [[nodiscard]] size_t size() const noexcept { return bytes_.size(); }

private:
    std::vector<std::byte> bytes_;
    uint8_t address_size_ = 8;
    uint8_t min_instruction_length_ = 1;
    int8_t line_base_ = 0;
    uint8_t line_range_ = 1;
};

}  // namespace lineflow
