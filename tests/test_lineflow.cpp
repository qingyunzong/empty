#include "lineflow/encoder.hpp"
#include "lineflow/lineflow.hpp"

#include <cstdint>
#include <algorithm>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace {

int g_check_count = 0;
int g_failure_count = 0;

void report_check(bool condition, const char* expression, const char* file, int line) {
    ++g_check_count;
    if (!condition) {
        ++g_failure_count;
        std::cerr << "FAIL " << file << ':' << line << " CHECK(" << expression << ")\n";
    }
}

#define CHECK(condition) \
    ::report_check(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

#define CHECK_EQ(actual, expected)                                                          \
    do {                                                                                    \
        const auto check_actual_ = (actual);                                                \
        const auto check_expected_ = (expected);                                            \
        ::report_check(check_actual_ == check_expected_, #actual " == " #expected,          \
                       __FILE__, __LINE__);                                                 \
        if (check_actual_ != check_expected_) {                                             \
            std::cerr << "  actual=" << check_actual_                                      \
                      << " expected=" << check_expected_ << '\n';                           \
        }                                                                                   \
    } while (false)

#define CHECK_LE(actual, limit)                                                             \
    ::report_check(static_cast<bool>((actual) <= (limit)), #actual " <= " #limit,         \
                   __FILE__, __LINE__)

using lineflow::DecodeOptions;
using lineflow::DecodeReport;
using lineflow::ErrorCode;
using lineflow::LineRow;
using lineflow::LineStreamWriter;
using lineflow::LineTable;
using lineflow::StreamDecoder;

std::vector<std::byte> many_rows(uint64_t count, uint8_t line_range = 1) {
    LineStreamWriter writer;
    writer.write_header(8, 1, 0, line_range, 1);
    for (uint64_t index = 0; index < count; ++index) {
        CHECK(writer.emit_special(1, 0));
    }
    writer.end_sequence();
    return writer.take();
}

void test_basic_special_and_copy_table() {
    LineStreamWriter writer;
    writer.write_header(8, 1, 0, 14, 1);
    CHECK(writer.emit_special(1, 1));
    writer.copy_row();
    writer.set_file(7);
    writer.set_column(3);
    writer.negate_statement();
    writer.set_prologue_end();
    writer.copy_row();
    writer.end_sequence();

    LineTable table(64U * 1024U);
    const DecodeReport report = lineflow::decode_line_table(writer.view(), table);
    CHECK(report.ok());
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::Ok));
    CHECK_EQ(table.rows().size(), 3U);
    CHECK_EQ(report.rows, 3U);
    CHECK_EQ(report.end_sequences, 1U);

    const LineRow& first = table.rows()[0];
    CHECK_EQ(first.address, 1ULL);
    CHECK_EQ(first.line, 2LL);
    CHECK_EQ(first.file, 1U);
    CHECK_EQ(first.column, 0U);
    CHECK_EQ(first.flags, static_cast<uint32_t>(lineflow::RowIsStatement));

    const LineRow& second = table.rows()[1];
    CHECK_EQ(second.address, 1ULL);
    CHECK_EQ(second.line, 2LL);
    CHECK_EQ(second.flags, static_cast<uint32_t>(lineflow::RowIsStatement));

    const LineRow& third = table.rows()[2];
    CHECK_EQ(third.address, 1ULL);
    CHECK_EQ(third.line, 2LL);
    CHECK_EQ(third.file, 7U);
    CHECK_EQ(third.column, 3U);
    CHECK_EQ(third.flags, static_cast<uint32_t>(lineflow::RowPrologueEnd));
}

void test_all_standard_and_extended_opcodes() {
    LineStreamWriter writer;
    writer.write_header(8, 2, -5, 14, 0);
    writer.set_address(0x1000U);
    writer.advance_pc_units(3);
    writer.advance_line(10);
    writer.set_file(2);
    writer.set_column(5);
    writer.set_basic_block();
    writer.set_epilogue_begin();
    writer.set_isa(9);
    writer.const_add_pc();
    writer.fixed_advance_pc(0x0010U);
    writer.negate_statement();
    writer.set_discriminator(0x1234U);
    writer.copy_row();
    writer.end_sequence();

    LineTable table(64U * 1024U);
    const DecodeReport report = lineflow::decode_line_table(writer.view(), table);
    CHECK(report.ok());
    CHECK_EQ(table.rows().size(), 1U);

    const LineRow& row = table.rows()[0];
    CHECK_EQ(row.address, 0x1038ULL);
    CHECK_EQ(row.line, 11LL);
    CHECK_EQ(row.file, 2U);
    CHECK_EQ(row.column, 5U);
    const uint32_t expected_flags =
        lineflow::RowIsStatement | lineflow::RowBasicBlock | lineflow::RowEpilogueBegin;
    CHECK_EQ(row.flags, expected_flags);
    CHECK_EQ(table.end_sequence_count(), 1U);
}

void test_negative_special_line_delta_remains_strict() {
    LineStreamWriter writer;
    writer.write_header(8, 1, -5, 14, 1);
    writer.advance_line(10);
    CHECK(writer.emit_special(0, -5));
    writer.end_sequence();

    LineTable table(64U * 1024U);
    const DecodeReport report = lineflow::decode_line_table(writer.view(), table);
    CHECK(report.ok());
    CHECK_EQ(table.rows().size(), 1U);
    CHECK_EQ(table.rows()[0].line, 6LL);
}

void test_negative_sleb_decoding() {
    LineStreamWriter writer;
    writer.write_header(8, 1, 0, 1, 1);
    writer.advance_line(-1);
    writer.copy_row();
    writer.end_sequence();

    LineTable table(1024U);
    DecodeOptions options;
    options.validate_line_domain = false;
    const DecodeReport report = lineflow::decode_line_table(writer.view(), table, options);
    CHECK(report.ok());
    CHECK_EQ(table.rows().size(), 1U);
    CHECK_EQ(table.rows()[0].line, 0LL);
}

void test_empty_and_truncated_inputs() {
    LineTable table(1024U);
    const std::vector<std::byte> empty;
    DecodeReport report = lineflow::decode_line_table(empty, table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::TruncatedInput));

    LineStreamWriter header_only;
    header_only.write_header();
    const std::vector<std::byte> full_header = header_only.take();
    const std::vector<std::byte> short_header(full_header.begin(), full_header.begin() + 15);
    report = lineflow::decode_line_table(short_header, table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::TruncatedInput));

    LineStreamWriter extended_truncated;
    extended_truncated.write_header();
    extended_truncated.emit_byte(0);
    extended_truncated.write_uleb128(5);
    extended_truncated.emit_byte(2);
    extended_truncated.emit_u64_le(0x1234U, 3);
    report = lineflow::decode_line_table(extended_truncated.view(), table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::TruncatedInput));

    LineStreamWriter no_terminator;
    no_terminator.write_header();
    no_terminator.copy_row();
    DecodeOptions lenient;
    lenient.require_terminator = false;
    report = lineflow::decode_line_table(no_terminator.view(), table, lenient);
    CHECK(report.ok());

    DecodeOptions strict;
    report = lineflow::decode_line_table(no_terminator.view(), table, strict);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::MissingTerminator));
}

void test_invalid_header_and_extended_opcode() {
    std::vector<std::byte> bad_magic(16, static_cast<std::byte>(0));
    bad_magic[0] = static_cast<std::byte>('X');
    LineTable table(1024U);
    DecodeReport report = lineflow::decode_line_table(bad_magic, table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::InvalidMagic));

    LineStreamWriter bad_address_size;
    bad_address_size.write_header(2, 1, 0, 1, 1);
    bad_address_size.end_sequence();
    report = lineflow::decode_line_table(bad_address_size.view(), table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::InvalidHeader));

    const std::vector<std::byte> unknown_extended = [] {
        LineStreamWriter writer;
        writer.write_header();
        writer.emit_byte(0);
        writer.write_uleb128(2);
        writer.emit_byte(9);
        writer.emit_byte(0);
        writer.end_sequence();
        return writer.take();
    }();
    report = lineflow::decode_line_table(unknown_extended, table);
    CHECK_EQ(static_cast<int>(report.code),
             static_cast<int>(ErrorCode::InvalidExtendedOpcode));
}

void test_long_leb_and_integer_wrap_are_rejected() {
    LineTable table(4096U);

    std::vector<std::byte> long_uleb;
    LineStreamWriter prefix;
    prefix.write_header();
    prefix.advance_pc_units(0);
    long_uleb = prefix.take();
    long_uleb.pop_back();
    for (int index = 0; index < 100; ++index) {
        long_uleb.push_back(static_cast<std::byte>(0x80U));
    }
    long_uleb.push_back(static_cast<std::byte>(0x00U));
    DecodeReport report = lineflow::decode_line_table(long_uleb, table);
    CHECK_EQ(static_cast<int>(report.code),
             static_cast<int>(ErrorCode::MalformedLeb128));

    std::vector<std::byte> shifting_uleb;
    LineStreamWriter shift_prefix;
    shift_prefix.write_header();
    shift_prefix.emit_byte(2);
    shifting_uleb = shift_prefix.take();
    for (int index = 0; index < 9; ++index) {
        shifting_uleb.push_back(static_cast<std::byte>(0x80U));
    }
    shifting_uleb.push_back(static_cast<std::byte>(0x03U));
    report = lineflow::decode_line_table(shifting_uleb, table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::IntegerOverflow));

    std::vector<std::byte> long_sleb;
    LineStreamWriter sleb_prefix;
    sleb_prefix.write_header();
    sleb_prefix.advance_line(0);
    long_sleb = sleb_prefix.take();
    long_sleb.pop_back();
    for (int index = 0; index < 100; ++index) {
        long_sleb.push_back(static_cast<std::byte>(0x80U));
    }
    long_sleb.push_back(static_cast<std::byte>(0x00U));
    report = lineflow::decode_line_table(long_sleb, table);
    CHECK_EQ(static_cast<int>(report.code),
             static_cast<int>(ErrorCode::MalformedLeb128));

    LineStreamWriter address_wrap;
    address_wrap.write_header(8, 1, 0, 1, 1);
    address_wrap.set_address(std::numeric_limits<uint64_t>::max());
    address_wrap.advance_pc_units(1);
    address_wrap.end_sequence();
    report = lineflow::decode_line_table(address_wrap.view(), table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::IntegerOverflow));

    LineStreamWriter scale_overflow;
    scale_overflow.write_header(8, 255, 0, 1, 1);
    scale_overflow.advance_pc_units(std::numeric_limits<uint64_t>::max());
    scale_overflow.end_sequence();
    report = lineflow::decode_line_table(scale_overflow.view(), table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::IntegerOverflow));

    LineStreamWriter line_wrap;
    line_wrap.write_header(8, 1, 0, 1, 1);
    line_wrap.advance_line(std::numeric_limits<int64_t>::max());
    line_wrap.end_sequence();
    report = lineflow::decode_line_table(line_wrap.view(), table);
    CHECK_EQ(static_cast<int>(report.code), static_cast<int>(ErrorCode::IntegerOverflow));
}

void test_step_and_memory_quotas() {
    const std::vector<std::byte> stream = many_rows(100);

    DecodeOptions step_options;
    step_options.limits.max_steps = 10;
    step_options.limits.max_memory_bytes = 64U * 1024U;
    LineTable step_table(64U * 1024U);
    DecodeReport report = decode_line_table(stream, step_table, step_options);
    CHECK_EQ(static_cast<int>(report.code),
             static_cast<int>(ErrorCode::StepQuotaExceeded));
    CHECK_EQ(report.steps, 10U);
    CHECK_EQ(step_table.rows().size(), 10U);

    const uint64_t memory_limit = sizeof(LineRow) * 3U;
    DecodeOptions memory_options;
    memory_options.limits.max_steps = 1'000'000U;
    memory_options.limits.max_memory_bytes = memory_limit;
    LineTable memory_table(memory_limit);
    report = decode_line_table(stream, memory_table, memory_options);
    CHECK_EQ(static_cast<int>(report.code),
             static_cast<int>(ErrorCode::MemoryQuotaExceeded));
    CHECK_EQ(memory_table.rows().size(), 3U);
    CHECK_LE(memory_table.logical_memory_bytes(), memory_limit);

    DecodeOptions zero_memory;
    zero_memory.limits.max_memory_bytes = 1;
    LineTable zero_table(1);
    report = decode_line_table(stream, zero_table, zero_memory);
    CHECK_EQ(static_cast<int>(report.code),
             static_cast<int>(ErrorCode::MemoryQuotaExceeded));
    CHECK_EQ(zero_table.rows().size(), 0U);
}

void test_streaming_chunk_equivalence() {
    const std::vector<std::byte> basic = [] {
        LineStreamWriter writer;
        writer.write_header(8, 1, -5, 14, 1);
        writer.set_address(0x2000U);
        writer.advance_line(100);
        for (uint64_t index = 0; index < 500; ++index) {
            CHECK(writer.emit_special(1, index % 7 == 0 ? -1 : 1));
            if (index % 17 == 0) {
                writer.set_column(static_cast<uint32_t>(index));
            }
        }
        writer.end_sequence();
        return writer.take();
    }();

    LineTable expected_table(64U * 1024U);
    DecodeOptions options;
    options.limits.max_steps = 100'000U;
    options.limits.max_memory_bytes = 16U * 1024U * 1024U;
    DecodeReport expected = decode_line_table(basic, expected_table, options);
    CHECK(expected.ok());

    const size_t chunk_sizes[] = {1, 2, 3, 5, 7, 13, 64, 127, 256, 4096};
    for (size_t chunk_size : chunk_sizes) {
        LineTable streamed_table(16U * 1024U * 1024U);
        StreamDecoder decoder(streamed_table, options);
        for (size_t offset = 0; offset < basic.size(); offset += chunk_size) {
            const size_t length = std::min(chunk_size, basic.size() - offset);
            const std::span<const std::byte> chunk(basic.data() + offset, length);
            const DecodeReport feed_report = decoder.feed(chunk);
            if (!feed_report.ok()) {
                CHECK(false);
                std::cerr << "chunk=" << chunk_size << " offset=" << offset
                          << " code=" << static_cast<int>(feed_report.code)
                          << " message=" << feed_report.message << '\n';
                break;
            }
        }
        const DecodeReport finish_report = decoder.finish();
        CHECK(finish_report.ok());
        CHECK_EQ(streamed_table.rows().size(), expected_table.rows().size());
        for (size_t index = 0; index < expected_table.rows().size(); ++index) {
            const LineRow& expected_row = expected_table.rows()[index];
            const LineRow& actual_row = streamed_table.rows()[index];
            CHECK_EQ(actual_row.address, expected_row.address);
            CHECK_EQ(actual_row.line, expected_row.line);
            CHECK_EQ(actual_row.file, expected_row.file);
            CHECK_EQ(actual_row.column, expected_row.column);
            CHECK_EQ(actual_row.flags, expected_row.flags);
        }
    }

    LineTable partial_table(16U * 1024U * 1024U);
    StreamDecoder partial_decoder(partial_table, options);
    const std::vector<std::byte> partial(
        basic.begin(),
        basic.begin() + static_cast<std::ptrdiff_t>(basic.size() - 1U));
    DecodeReport feed_report = partial_decoder.feed(partial);
    CHECK(feed_report.ok());
    const DecodeReport finish_report = partial_decoder.finish();
    CHECK_EQ(static_cast<int>(finish_report.code),
             static_cast<int>(ErrorCode::TruncatedInput));
}

void test_multiple_sequences_reset_state() {
    LineStreamWriter writer;
    writer.write_header(8, 1, 0, 1, 1);
    writer.set_address(100);
    writer.copy_row();
    writer.end_sequence();
    writer.set_address(200);
    writer.copy_row();
    writer.end_sequence();

    LineTable table(64U * 1024U);
    DecodeReport report = decode_line_table(writer.view(), table);
    CHECK(report.ok());
    CHECK_EQ(report.end_sequences, 2U);
    CHECK_EQ(table.rows().size(), 2U);
    CHECK_EQ(table.rows()[0].address, 100ULL);
    CHECK_EQ(table.rows()[1].address, 200ULL);
    CHECK_EQ(table.rows()[1].line, 1LL);
}

}  // namespace

int main() {
    test_basic_special_and_copy_table();
    test_all_standard_and_extended_opcodes();
    test_negative_special_line_delta_remains_strict();
    test_negative_sleb_decoding();
    test_empty_and_truncated_inputs();
    test_invalid_header_and_extended_opcode();
    test_long_leb_and_integer_wrap_are_rejected();
    test_step_and_memory_quotas();
    test_streaming_chunk_equivalence();
    test_multiple_sequences_reset_state();

    std::cout << "LineFlow unit checks: " << g_check_count << " passed, "
              << g_failure_count << " failed\n";
    return g_failure_count == 0 ? 0 : 1;
}
