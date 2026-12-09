#include "lineflow/lineflow.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace lineflow {

const char* error_code_name(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "ok";
        case ErrorCode::InvalidArgument: return "invalid argument";
        case ErrorCode::InvalidMagic: return "invalid line-flow magic";
        case ErrorCode::UnsupportedVersion: return "unsupported format version";
        case ErrorCode::InvalidHeader: return "invalid line-flow header";
        case ErrorCode::TruncatedInput: return "truncated line instruction";
        case ErrorCode::MalformedLeb128: return "malformed or overlong LEB128 integer";
        case ErrorCode::IntegerOverflow: return "integer overflow or wrap";
        case ErrorCode::InvalidOpcode: return "invalid line opcode";
        case ErrorCode::InvalidExtendedOpcode: return "invalid extended line opcode";
        case ErrorCode::ExtendedLength: return "invalid extended opcode length";
        case ErrorCode::InvalidInstruction: return "invalid line instruction";
        case ErrorCode::StepQuotaExceeded: return "step quota exceeded";
        case ErrorCode::MemoryQuotaExceeded: return "memory quota exceeded";
        case ErrorCode::PendingQuotaExceeded: return "pending stream quota exceeded";
        case ErrorCode::MissingTerminator: return "missing end-sequence marker";
        case ErrorCode::TrailingInput: return "trailing bytes after line program";
        case ErrorCode::SinkFailure: return "row sink rejected a row";
        case ErrorCode::StreamFinished: return "stream decoder already finished";
    }
    return "unknown error";
}

LineTable::LineTable(uint64_t max_memory_bytes)
    : max_memory_bytes_(max_memory_bytes == 0 ? 1 : max_memory_bytes) {}

void LineTable::set_memory_limit(uint64_t max_memory_bytes) noexcept {
    max_memory_bytes_ = max_memory_bytes == 0 ? 1 : max_memory_bytes;
}

bool LineTable::on_row(const LineRow& row) {
    const uint64_t row_budget = max_memory_bytes_ / sizeof(LineRow);
    if (static_cast<uint64_t>(rows_.size()) >= row_budget) {
        return false;
    }

    if (rows_.size() == rows_.capacity()) {
        const uint64_t current_capacity = static_cast<uint64_t>(rows_.capacity());
        const uint64_t required_capacity = static_cast<uint64_t>(rows_.size()) + 1;
        const uint64_t doubled_capacity =
            current_capacity == 0 ? 1 : std::max(required_capacity, current_capacity * 2U);
        const uint64_t maximum_capacity = max_memory_bytes_ / sizeof(LineRow);
        const uint64_t target_capacity =
            std::min(doubled_capacity, maximum_capacity);
        if (target_capacity < required_capacity) {
            return false;
        }
        rows_.reserve(static_cast<size_t>(target_capacity));
    }

    rows_.push_back(row);
    return true;
}

void LineTable::on_end_sequence(uint64_t sequence_index,
                               const LineRow& terminal_state) {
    (void)sequence_index;
    (void)terminal_state;
    ++end_sequences_;
}

const std::vector<LineRow>& LineTable::rows() const noexcept {
    return rows_;
}

std::vector<LineRow> LineTable::take_rows() noexcept {
    return std::move(rows_);
}

uint64_t LineTable::logical_memory_bytes() const noexcept {
    return static_cast<uint64_t>(rows_.size()) * sizeof(LineRow);
}

uint64_t LineTable::allocated_memory_bytes() const noexcept {
    return static_cast<uint64_t>(rows_.capacity()) * sizeof(LineRow);
}

uint64_t LineTable::end_sequence_count() const noexcept {
    return end_sequences_;
}

void LineTable::clear() noexcept {
    rows_.clear();
    end_sequences_ = 0;
}

namespace {

enum class RunOutcome : uint8_t { Completed, Incomplete, Failed };

class SpanCursor {
public:
    explicit SpanCursor(std::span<const std::byte> input)
        : data_(input.data()), size_(input.size()) {}

    bool read_byte(uint8_t& value) {
        if (position_ >= size_) {
            return false;
        }
        value = static_cast<uint8_t>(data_[position_]);
        ++position_;
        return true;
    }

    [[nodiscard]] size_t position() const noexcept { return position_; }
    [[nodiscard]] size_t remaining() const noexcept { return size_ - position_; }

private:
    const std::byte* data_;
    size_t size_;
    size_t position_ = 0;
};

class JoinedCursor {
public:
    JoinedCursor(std::span<const std::byte> first, std::span<const std::byte> second)
        : first_(first), second_(second) {}

    bool read_byte(uint8_t& value) {
        if (segment_ == 0 && position_ >= first_.size()) {
            segment_ = 1;
            position_ = 0;
        }
        if (segment_ == 1 && position_ >= second_.size()) {
            segment_ = 2;
            position_ = 0;
        }
        if (segment_ >= 2) {
            return false;
        }

        const std::byte byte = segment_ == 0 ? first_[position_] : second_[position_];
        value = static_cast<uint8_t>(byte);
        ++position_;
        ++logical_position_;
        return true;
    }

    [[nodiscard]] size_t position() const noexcept { return logical_position_; }

    [[nodiscard]] size_t remaining() const noexcept {
        if (segment_ == 0) {
            return first_.size() - position_ + second_.size();
        }
        if (segment_ == 1) {
            return second_.size() - position_;
        }
        return 0;
    }

    [[nodiscard]] std::vector<std::byte> suffix_from(size_t start) const {
        std::vector<std::byte> suffix;
        size_t logical = 0;

        auto append_segment = [&](std::span<const std::byte> segment) {
            const size_t begin = start > logical ? start - logical : 0;
            if (begin < segment.size()) {
                suffix.insert(suffix.end(), segment.begin() + static_cast<ptrdiff_t>(begin),
                              segment.end());
            }
            logical += segment.size();
        };

        append_segment(first_);
        append_segment(second_);
        return suffix;
    }

private:
    std::span<const std::byte> first_;
    std::span<const std::byte> second_;
    size_t segment_ = 0;
    size_t position_ = 0;
    size_t logical_position_ = 0;
};

template <class Cursor>
bool read_u8(Cursor& cursor, uint8_t& value) {
    return cursor.read_byte(value);
}

template <class Cursor>
bool read_u16_le(Cursor& cursor, uint16_t& value) {
    uint8_t low = 0;
    uint8_t high = 0;
    if (!read_u8(cursor, low) || !read_u8(cursor, high)) {
        return false;
    }
    value = static_cast<uint16_t>(low) |
            static_cast<uint16_t>(static_cast<uint16_t>(high) << 8);
    return true;
}

template <class Cursor>
bool read_fixed_le(Cursor& cursor, uint8_t size, uint64_t& value) {
    value = 0;
    for (uint8_t index = 0; index < size; ++index) {
        uint8_t byte = 0;
        if (!read_u8(cursor, byte)) {
            return false;
        }
        value |= static_cast<uint64_t>(byte) << (index * 8U);
    }
    return true;
}

template <class Cursor>
bool read_uleb128(Cursor& cursor, uint64_t& value, ErrorCode& error, std::string& message) {
    value = 0;

    for (uint8_t index = 0; index < 10; ++index) {
        uint8_t byte = 0;
        if (!read_u8(cursor, byte)) {
            error = ErrorCode::TruncatedInput;
            message = "truncated ULEB128 integer";
            return false;
        }

        const uint64_t payload = static_cast<uint64_t>(byte) & 0x7fU;
        if (index == 9) {
            if ((byte & 0x80U) != 0) {
                error = ErrorCode::MalformedLeb128;
                message = "ULEB128 continuation sequence exceeds ten bytes";
                return false;
            }
            if (payload > 1U) {
                error = ErrorCode::IntegerOverflow;
                message = "ULEB128 value exceeds 64 bits";
                return false;
            }
            value |= payload << 63;
            return true;
        }

        value |= payload << (index * 7U);
        if ((byte & 0x80U) == 0) {
            return true;
        }
    }

    error = ErrorCode::MalformedLeb128;
    message = "ULEB128 continuation sequence exceeds ten bytes";
    return false;
}

template <class Cursor>
bool read_sleb128(Cursor& cursor, int64_t& value, ErrorCode& error, std::string& message) {
    uint64_t bits = 0;

    for (uint8_t index = 0; index < 10; ++index) {
        uint8_t byte = 0;
        if (!read_u8(cursor, byte)) {
            error = ErrorCode::TruncatedInput;
            message = "truncated SLEB128 integer";
            return false;
        }

        const uint64_t payload = static_cast<uint64_t>(byte) & 0x7fU;
        if (index == 9) {
            if ((byte & 0x80U) != 0) {
                error = ErrorCode::MalformedLeb128;
                message = "SLEB128 continuation sequence exceeds ten bytes";
                return false;
            }

            const bool negative = (byte & 0x40U) != 0;
            const uint64_t extension_bits = payload & 0x7eU;
            const uint64_t expected_extension = negative ? 0x7eU : 0x00U;
            if (extension_bits != expected_extension ||
                ((payload & 0x01U) != 0) != negative) {
                error = ErrorCode::IntegerOverflow;
                message = "SLEB128 value exceeds signed 64-bit range";
                return false;
            }
            bits |= (payload & 0x01U) << 63;
            value = std::bit_cast<int64_t>(bits);
            return true;
        }

        bits |= payload << (index * 7U);
        if ((byte & 0x80U) == 0) {
            const int sign_extension_shift = static_cast<int>(index * 7U + 7U);
            if ((byte & 0x40U) != 0 && sign_extension_shift < 64) {
                bits |= ~uint64_t{0} << sign_extension_shift;
            }
            value = std::bit_cast<int64_t>(bits);
            return true;
        }
    }

    error = ErrorCode::MalformedLeb128;
    message = "SLEB128 continuation sequence exceeds ten bytes";
    return false;
}

struct ProgramHeader {
    uint8_t address_size = 8;
    uint8_t min_instruction_length = 1;
    int32_t line_base = 0;
    uint8_t line_range = 1;
    uint8_t default_is_stmt = 1;
};

struct Registers {
    uint64_t address = 0;
    int64_t line = 1;
    uint64_t file = 1;
    uint64_t column = 0;
    uint32_t flags = RowIsStatement;
    uint32_t isa = 0;
    uint32_t discriminator = 0;
};

struct EngineState {
    bool header_parsed = false;
    ProgramHeader header;
    Registers registers;
    uint64_t steps = 0;
    uint64_t rows = 0;
    uint64_t end_sequences = 0;
    bool end_seen = false;
};

template <class Cursor>
bool parse_header(Cursor& cursor, ProgramHeader& header, ErrorCode& error, std::string& message) {
    std::array<uint8_t, kHeaderSize> raw{};
    for (uint8_t& byte : raw) {
        if (!read_u8(cursor, byte)) {
            error = ErrorCode::TruncatedInput;
            message = "header is shorter than sixteen bytes";
            return false;
        }
    }

    if (raw[0] != kMagic0 || raw[1] != kMagic1 || raw[2] != kMagic2 || raw[3] != kMagic3) {
        error = ErrorCode::InvalidMagic;
        message = "input is not a LineFlow line instruction stream";
        return false;
    }
    if (raw[4] != static_cast<uint8_t>(kFormatVersion)) {
        error = ErrorCode::UnsupportedVersion;
        message = "unsupported LineFlow format version";
        return false;
    }
    if (raw[5] != 4 && raw[5] != 8) {
        error = ErrorCode::InvalidHeader;
        message = "address size must be four or eight bytes";
        return false;
    }
    if (raw[6] == 0) {
        error = ErrorCode::InvalidHeader;
        message = "minimum instruction length must be nonzero";
        return false;
    }
    if (raw[8] == 0) {
        error = ErrorCode::InvalidHeader;
        message = "line range must be nonzero";
        return false;
    }
    if (raw[9] != kOpcodeBase) {
        error = ErrorCode::InvalidHeader;
        message = "opcode base must be thirteen";
        return false;
    }
    if (raw[10] > 1) {
        error = ErrorCode::InvalidHeader;
        message = "default is-statement flag must be zero or one";
        return false;
    }
    if (raw[11] != 0 || raw[12] != 0 || raw[13] != 0 || raw[14] != 0 || raw[15] != 0) {
        error = ErrorCode::InvalidHeader;
        message = "reserved header bytes are nonzero";
        return false;
    }

    header.address_size = raw[5];
    header.min_instruction_length = raw[6];
    header.line_base = (raw[7] & 0x80U) != 0
                           ? static_cast<int32_t>(raw[7]) - 256
                           : static_cast<int32_t>(raw[7]);
    header.line_range = raw[8];
    header.default_is_stmt = raw[10];
    return true;
}

LineRow make_row(const Registers& registers) {
    LineRow row;
    row.address = registers.address;
    row.line = registers.line;
    row.file = static_cast<uint32_t>(registers.file);
    row.column = static_cast<uint32_t>(registers.column);
    row.flags = registers.flags;
    return row;
}

bool add_address(Registers& registers, uint64_t increment, ErrorCode& error, std::string& message) {
    uint64_t result = 0;
    if (__builtin_add_overflow(registers.address, increment, &result)) {
        error = ErrorCode::IntegerOverflow;
        message = "address advance wraps beyond sixty-four bits";
        return false;
    }
    registers.address = result;
    return true;
}

bool add_address_units(Registers& registers, uint64_t units, uint8_t min_instruction_length,
                       ErrorCode& error, std::string& message) {
    uint64_t increment = 0;
    if (__builtin_mul_overflow(units, static_cast<uint64_t>(min_instruction_length), &increment)) {
        error = ErrorCode::IntegerOverflow;
        message = "instruction-length scaling overflows sixty-four bits";
        return false;
    }
    return add_address(registers, increment, error, message);
}

bool add_line(Registers& registers, int64_t delta, bool validate_domain,
              ErrorCode& error, std::string& message) {
    int64_t result = 0;
    if (__builtin_add_overflow(registers.line, delta, &result)) {
        error = ErrorCode::IntegerOverflow;
        message = "line advance wraps beyond signed sixty-four bits";
        return false;
    }

    registers.line = result;
    if (validate_domain &&
        (registers.line < 1 || registers.line > static_cast<int64_t>(kMaxRepresentableLine))) {
        error = ErrorCode::IntegerOverflow;
        message = "restored line number is outside the strict unsigned thirty-two-bit domain";
        return false;
    }
    return true;
}

template <class Cursor>
bool read_u32_leb(Cursor& cursor, uint64_t& value, ErrorCode& error, std::string& message) {
    if (!read_uleb128(cursor, value, error, message)) {
        return false;
    }
    if (value > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
        error = ErrorCode::IntegerOverflow;
        message = "LEB128 value does not fit in thirty-two bits";
        return false;
    }
    return true;
}

void reset_registers(Registers& registers, const ProgramHeader& header) {
    registers = Registers{};
    registers.flags = header.default_is_stmt != 0 ? RowIsStatement : RowNone;
}

template <class Cursor>
RunOutcome run_engine(Cursor& cursor, EngineState& state, const DecodeOptions& options,
                      LineSink& sink, DecodeReport& report, size_t& pending_unit_start) {
    auto fail = [&](ErrorCode failure_code, std::string failure_message) -> RunOutcome {
        report.code = failure_code;
        report.message = std::move(failure_message);
        report.steps = state.steps;
        report.rows = state.rows;
        report.end_sequences = state.end_sequences;
        report.end_seen = state.end_seen;
        return RunOutcome::Failed;
    };

    auto emit_row = [&](const Registers& registers) -> bool {
        const uint64_t memory_row_capacity =
            options.limits.max_memory_bytes / sizeof(LineRow);
        if (state.rows >= memory_row_capacity) {
            report.code = ErrorCode::MemoryQuotaExceeded;
            report.message = "decoded row count exceeds the memory quota";
            return false;
        }

        const LineRow row = make_row(registers);
        if (options.validate_line_domain &&
            (row.line < 1 || row.line > static_cast<int64_t>(kMaxRepresentableLine))) {
            report.code = ErrorCode::IntegerOverflow;
            report.message = "restored line number is outside the strict table domain";
            return false;
        }
        if (!sink.on_row(row)) {
            report.code = ErrorCode::SinkFailure;
            report.message = "line table sink rejected a decoded row";
            return false;
        }
        ++state.rows;
        return true;
    };

    if (!state.header_parsed) {
        ErrorCode header_error = ErrorCode::Ok;
        std::string header_message;
        if (!parse_header(cursor, state.header, header_error, header_message)) {
            pending_unit_start = 0;
            if (header_error == ErrorCode::TruncatedInput) {
                return RunOutcome::Incomplete;
            }
            return fail(header_error, std::move(header_message));
        }
        state.header_parsed = true;
        state.registers.flags =
            state.header.default_is_stmt != 0 ? RowIsStatement : RowNone;
    }

    while (true) {
        pending_unit_start = cursor.position();

        uint8_t opcode = 0;
        if (!read_u8(cursor, opcode)) {
            return RunOutcome::Completed;
        }

        if (state.steps >= options.limits.max_steps) {
            return fail(ErrorCode::StepQuotaExceeded,
                        "state machine step quota was reached before the next instruction");
        }

        ErrorCode operand_error = ErrorCode::Ok;
        std::string operand_message;

        if (opcode == 0) {
            uint64_t payload_length = 0;
            if (!read_uleb128(cursor, payload_length, operand_error, operand_message)) {
                if (operand_error == ErrorCode::TruncatedInput) {
                    return RunOutcome::Incomplete;
                }
                return fail(operand_error, std::move(operand_message));
            }

            if (payload_length < 1 || payload_length > kMaxExtendedPayloadBytes) {
                return fail(ErrorCode::ExtendedLength,
                            "extended opcode length is zero or exceeds protocol limit");
            }
            if (payload_length > static_cast<uint64_t>(cursor.remaining())) {
                return RunOutcome::Incomplete;
            }

            const size_t payload_start = cursor.position();
            uint8_t extended_op = 0;
            if (!read_u8(cursor, extended_op)) {
                return RunOutcome::Incomplete;
            }

            switch (extended_op) {
                case 1: {
                    if (payload_length != 1) {
                        return fail(ErrorCode::ExtendedLength,
                                    "end_sequence extended payload has invalid length");
                    }
                    ++state.end_sequences;
                    state.end_seen = true;
                    LineRow terminal = make_row(state.registers);
                    terminal.flags |= RowEndSequence;
                    sink.on_end_sequence(state.end_sequences, terminal);
                    reset_registers(state.registers, state.header);
                    break;
                }

                case 2: {
                    uint64_t address = 0;
                    if (!read_fixed_le(cursor, state.header.address_size, address)) {
                        return RunOutcome::Incomplete;
                    }
                    if (cursor.position() - payload_start != static_cast<size_t>(payload_length)) {
                        return fail(ErrorCode::ExtendedLength,
                                    "set_address extended payload length mismatch");
                    }
                    state.registers.address = address;
                    break;
                }

                case 4: {
                    uint64_t discriminator = 0;
                    if (!read_u32_leb(cursor, discriminator, operand_error, operand_message)) {
                        if (operand_error == ErrorCode::TruncatedInput) {
                            return RunOutcome::Incomplete;
                        }
                        return fail(operand_error, std::move(operand_message));
                    }
                    if (cursor.position() - payload_start != static_cast<size_t>(payload_length)) {
                        return fail(ErrorCode::ExtendedLength,
                                    "set_discriminator extended payload length mismatch");
                    }
                    state.registers.discriminator = static_cast<uint32_t>(discriminator);
                    break;
                }

                default:
                    return fail(ErrorCode::InvalidExtendedOpcode,
                                "unsupported or unknown extended line opcode");
            }
        } else if (opcode < kOpcodeBase) {
            switch (opcode) {
                case 1: {
                    if (!emit_row(state.registers)) {
                        return RunOutcome::Failed;
                    }
                    break;
                }

                case 2: {
                    uint64_t units = 0;
                    if (!read_uleb128(cursor, units, operand_error, operand_message)) {
                        if (operand_error == ErrorCode::TruncatedInput) {
                            return RunOutcome::Incomplete;
                        }
                        return fail(operand_error, std::move(operand_message));
                    }
                    if (!add_address_units(state.registers, units,
                                            state.header.min_instruction_length,
                                            operand_error, operand_message)) {
                        return fail(operand_error, std::move(operand_message));
                    }
                    break;
                }

                case 3: {
                    int64_t delta = 0;
                    if (!read_sleb128(cursor, delta, operand_error, operand_message)) {
                        if (operand_error == ErrorCode::TruncatedInput) {
                            return RunOutcome::Incomplete;
                        }
                        return fail(operand_error, std::move(operand_message));
                    }
                    if (!add_line(state.registers, delta, options.validate_line_domain,
                                  operand_error, operand_message)) {
                        return fail(operand_error, std::move(operand_message));
                    }
                    break;
                }

                case 4: {
                    uint64_t file = 0;
                    if (!read_u32_leb(cursor, file, operand_error, operand_message)) {
                        if (operand_error == ErrorCode::TruncatedInput) {
                            return RunOutcome::Incomplete;
                        }
                        return fail(operand_error, std::move(operand_message));
                    }
                    state.registers.file = file;
                    break;
                }

                case 5: {
                    uint64_t column = 0;
                    if (!read_u32_leb(cursor, column, operand_error, operand_message)) {
                        if (operand_error == ErrorCode::TruncatedInput) {
                            return RunOutcome::Incomplete;
                        }
                        return fail(operand_error, std::move(operand_message));
                    }
                    state.registers.column = column;
                    break;
                }

                case 6:
                    state.registers.flags ^= RowIsStatement;
                    break;

                case 7:
                    state.registers.flags |= RowBasicBlock;
                    break;

                case 8: {
                    const uint64_t units =
                        static_cast<uint64_t>(255U - kOpcodeBase) / state.header.line_range;
                    if (!add_address_units(state.registers, units,
                                            state.header.min_instruction_length,
                                            operand_error, operand_message)) {
                        return fail(operand_error, std::move(operand_message));
                    }
                    break;
                }

                case 9: {
                    uint16_t units = 0;
                    if (!read_u16_le(cursor, units)) {
                        return RunOutcome::Incomplete;
                    }
                    if (!add_address(state.registers, static_cast<uint64_t>(units),
                                     operand_error, operand_message)) {
                        return fail(operand_error, std::move(operand_message));
                    }
                    break;
                }

                case 10:
                    state.registers.flags |= RowPrologueEnd;
                    break;

                case 11:
                    state.registers.flags |= RowEpilogueBegin;
                    break;

                case 12: {
                    uint64_t isa = 0;
                    if (!read_u32_leb(cursor, isa, operand_error, operand_message)) {
                        if (operand_error == ErrorCode::TruncatedInput) {
                            return RunOutcome::Incomplete;
                        }
                        return fail(operand_error, std::move(operand_message));
                    }
                    state.registers.isa = static_cast<uint32_t>(isa);
                    break;
                }

                default:
                    return fail(ErrorCode::InvalidOpcode, "unsupported standard line opcode");
            }
        } else {
            const uint8_t adjusted = static_cast<uint8_t>(opcode - kOpcodeBase);
            const uint8_t remainder =
                static_cast<uint8_t>(adjusted % state.header.line_range);
            const int32_t line_delta =
                state.header.line_base + static_cast<int32_t>(remainder);
            const uint64_t address_units =
                static_cast<uint64_t>(adjusted / state.header.line_range);

            if (!add_line(state.registers, static_cast<int64_t>(line_delta),
                          options.validate_line_domain, operand_error, operand_message)) {
                return fail(operand_error, std::move(operand_message));
            }
            if (!add_address_units(state.registers, address_units,
                                   state.header.min_instruction_length,
                                   operand_error, operand_message)) {
                return fail(operand_error, std::move(operand_message));
            }
            if (!emit_row(state.registers)) {
                return RunOutcome::Failed;
            }
        }

        ++state.steps;
    }
}

}  // namespace

DecodeReport decode_line_stream(std::span<const std::byte> input,
                               LineSink& sink,
                               const DecodeOptions& options) {
    DecodeReport report;
    EngineState state;
    SpanCursor cursor(input);
    size_t pending_unit_start = 0;

    const RunOutcome outcome =
        run_engine(cursor, state, options, sink, report, pending_unit_start);

    report.steps = state.steps;
    report.rows = state.rows;
    report.end_sequences = state.end_sequences;
    report.end_seen = state.end_seen;
    report.bytes_consumed = cursor.position();

    if (outcome == RunOutcome::Incomplete) {
        report.code = ErrorCode::TruncatedInput;
        if (report.message.empty()) {
            report.message = "input ended in the middle of a line instruction";
        }
    } else if (outcome == RunOutcome::Completed && options.require_terminator &&
               !state.end_seen) {
        report.code = ErrorCode::MissingTerminator;
        report.message = "line program has no DW_LNE_end_sequence marker";
    }

    return report;
}

DecodeReport decode_line_table(std::span<const std::byte> input,
                               LineTable& table,
                               const DecodeOptions& options) {
    table.set_memory_limit(options.limits.max_memory_bytes);
    return decode_line_stream(input, table, options);
}

struct StreamDecoder::Impl {
    LineSink& sink;
    DecodeOptions options;
    DecodeReport report;
    EngineState state;
    std::vector<std::byte> residue;
    uint64_t total_fed = 0;
    bool finished = false;

    Impl(LineSink& target_sink, DecodeOptions decode_options)
        : sink(target_sink), options(std::move(decode_options)) {}
};

StreamDecoder::StreamDecoder(LineSink& sink, DecodeOptions options)
    : impl_(std::make_unique<Impl>(sink, std::move(options))) {}

StreamDecoder::~StreamDecoder() = default;

DecodeReport StreamDecoder::feed(std::span<const std::byte> chunk) {
    Impl& implementation = *impl_;
    if (implementation.finished) {
        return implementation.report;
    }
    if (implementation.report.code != ErrorCode::Ok) {
        implementation.finished = true;
        return implementation.report;
    }

    implementation.total_fed += static_cast<uint64_t>(chunk.size());
    JoinedCursor cursor(implementation.residue, chunk);
    size_t pending_unit_start = 0;
    const RunOutcome outcome =
        run_engine(cursor, implementation.state, implementation.options,
                   implementation.sink, implementation.report, pending_unit_start);

    implementation.report.steps = implementation.state.steps;
    implementation.report.rows = implementation.state.rows;
    implementation.report.end_sequences = implementation.state.end_sequences;
    implementation.report.end_seen = implementation.state.end_seen;

    if (outcome == RunOutcome::Failed) {
        implementation.finished = true;
        const uint64_t old_residue_size =
            static_cast<uint64_t>(implementation.residue.size());
        const uint64_t chunk_size = static_cast<uint64_t>(chunk.size());
        const uint64_t joined_position = static_cast<uint64_t>(cursor.position());
        if (joined_position <= old_residue_size) {
            implementation.report.bytes_consumed =
                implementation.total_fed - chunk_size - old_residue_size + joined_position;
        } else {
            implementation.report.bytes_consumed =
                implementation.total_fed - chunk_size +
                (joined_position - old_residue_size);
        }
        return implementation.report;
    }

    if (outcome == RunOutcome::Incomplete) {
        implementation.residue = cursor.suffix_from(pending_unit_start);
        if (static_cast<uint64_t>(implementation.residue.size()) >
            kMaxProtocolPendingBytes) {
            implementation.report.code = ErrorCode::PendingQuotaExceeded;
            implementation.report.message = "incomplete instruction pending buffer exceeds protocol limit";
            implementation.finished = true;
            return implementation.report;
        }
    } else {
        implementation.residue.clear();
        implementation.report.code = ErrorCode::Ok;
        implementation.report.message.clear();
    }

    implementation.report.bytes_consumed =
        implementation.total_fed - static_cast<uint64_t>(implementation.residue.size());
    return implementation.report;
}

DecodeReport StreamDecoder::finish() {
    Impl& implementation = *impl_;
    if (implementation.finished) {
        return implementation.report;
    }

    if (implementation.report.code != ErrorCode::Ok) {
        implementation.finished = true;
        return implementation.report;
    }

    if (!implementation.residue.empty()) {
        implementation.report.code = ErrorCode::TruncatedInput;
        implementation.report.message = "stream ended in the middle of a line instruction";
        implementation.finished = true;
        return implementation.report;
    }

    if (implementation.options.require_terminator && !implementation.state.end_seen) {
        implementation.report.code = ErrorCode::MissingTerminator;
        implementation.report.message = "line program has no DW_LNE_end_sequence marker";
        implementation.finished = true;
        return implementation.report;
    }

    implementation.report.code = ErrorCode::Ok;
    implementation.report.message.clear();
    implementation.finished = true;
    return implementation.report;
}

const DecodeReport& StreamDecoder::report() const noexcept {
    return impl_->report;
}

void StreamDecoder::reset() {
    Impl& implementation = *impl_;
    implementation.state = EngineState{};
    implementation.report = DecodeReport{};
    implementation.residue.clear();
    implementation.total_fed = 0;
    implementation.finished = false;
}

}  // namespace lineflow
