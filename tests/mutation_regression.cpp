#include "lineflow/encoder.hpp"
#include "lineflow/lineflow.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <limits>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Bytes = std::vector<std::byte>;
using lineflow::DecodeOptions;
using lineflow::DecodeReport;
using lineflow::ErrorCode;
using lineflow::LineRow;
using lineflow::LineStreamWriter;
using lineflow::LineTable;
using lineflow::StreamDecoder;

uint64_t g_case_count = 0;
uint64_t g_failure_count = 0;

void expect_true(bool condition, std::string_view context) {
    ++g_case_count;
    if (!condition) {
        ++g_failure_count;
        std::cerr << "MUTATION FAIL: " << context << '\n';
    }
}

Bytes seed_full_program() {
    LineStreamWriter writer;
    writer.write_header(8, 1, -5, 14, 1);
    writer.set_address(0x1000U);
    writer.advance_pc_units(4);
    writer.advance_line(2);
    writer.set_file(3);
    writer.set_column(9);
    writer.negate_statement();
    writer.set_basic_block();
    writer.set_prologue_end();
    writer.copy_row();
    writer.negate_statement();
    writer.set_epilogue_begin();
    writer.const_add_pc();
    writer.fixed_advance_pc(0x0008U);
    writer.set_isa(4);
    writer.set_discriminator(7);
    for (uint32_t index = 0; index < 32; ++index) {
        expect_true(writer.emit_special(1, (index % 5U == 0U) ? -1 : 1),
                    "seed full special encoding");
    }
    writer.end_sequence();
    return writer.take();
}

Bytes seed_compact_million_style(uint32_t rows) {
    LineStreamWriter writer;
    writer.write_header(8, 1, 0, 1, 1);
    for (uint32_t index = 0; index < rows; ++index) {
        expect_true(writer.emit_special(1, 0), "compact special encoding");
    }
    writer.end_sequence();
    return writer.take();
}

Bytes seed_address4_extremes() {
    LineStreamWriter writer;
    writer.write_header(4, 3, -128, 255, 0);
    writer.set_address(0xffff'fff0U, 4);
    expect_true(writer.emit_special(0, 114), "address4 extreme special");
    writer.fixed_advance_pc(0x000fU);
    writer.end_sequence();
    return writer.take();
}

Bytes long_uleb_attack(uint8_t opcode, int continuation_count) {
    LineStreamWriter writer;
    writer.write_header();
    writer.emit_byte(opcode);
    Bytes result = writer.take();
    for (int index = 0; index < continuation_count; ++index) {
        result.push_back(static_cast<std::byte>(0x80U));
    }
    result.push_back(static_cast<std::byte>(0x00U));
    return result;
}

Bytes huge_extended_length_attack() {
    LineStreamWriter writer;
    writer.write_header();
    writer.emit_byte(0);
    writer.write_uleb128(std::numeric_limits<uint64_t>::max());
    writer.emit_byte(2);
    return writer.take();
}

Bytes unclosed_extended_attack() {
    LineStreamWriter writer;
    writer.write_header();
    writer.emit_byte(0);
    writer.write_uleb128(64);
    writer.emit_byte(2);
    writer.emit_u64_le(0x01020304U, 4);
    return writer.take();
}

Bytes address_wrap_attack() {
    LineStreamWriter writer;
    writer.write_header(8, 1, 0, 1, 1);
    writer.set_address(std::numeric_limits<uint64_t>::max());
    writer.advance_pc_units(1);
    writer.end_sequence();
    return writer.take();
}

Bytes line_wrap_attack() {
    LineStreamWriter writer;
    writer.write_header(8, 1, 0, 1, 1);
    writer.advance_line(std::numeric_limits<int64_t>::max());
    writer.end_sequence();
    return writer.take();
}

Bytes memory_bomb_attack(uint32_t rows) {
    return seed_compact_million_style(rows);
}

void validate_successful_table(const DecodeReport& report, const LineTable& table,
                             const DecodeOptions& options, std::string_view context) {
    expect_true(report.ok(), context);
    expect_true(report.rows == table.rows().size(), "report/table row count agreement");
    expect_true(report.end_seen && table.end_sequence_count() > 0, "strict terminator");
    expect_true(table.logical_memory_bytes() <= options.limits.max_memory_bytes,
                "table stays inside memory quota");
    for (const LineRow& row : table.rows()) {
        expect_true(row.line >= 1 &&
                        row.line <= static_cast<int64_t>(lineflow::kMaxRepresentableLine),
                    "mutated output line domain");
        expect_true(row.file <= std::numeric_limits<uint32_t>::max(), "file domain");
        expect_true(row.column <= std::numeric_limits<uint32_t>::max(), "column domain");
    }
}

void check_input_pair(const Bytes& input, uint64_t case_id) {
    DecodeOptions options;
    options.limits.max_steps = 200'000;
    options.limits.max_memory_bytes = 32U * 1024U * 1024U;

    LineTable one_shot_table(options.limits.max_memory_bytes);
    const DecodeReport one_shot = lineflow::decode_line_table(input, one_shot_table, options);
    if (one_shot.ok()) {
        validate_successful_table(one_shot, one_shot_table, options,
                                  "one-shot mutated stream");
    } else {
        expect_true(one_shot.code != ErrorCode::Ok, "one-shot mutation error code");
    }

    LineTable streamed_table(options.limits.max_memory_bytes);
    StreamDecoder decoder(streamed_table, options);
    size_t offset = 0;
    bool feed_failed = false;
    while (offset < input.size()) {
        const size_t chunk_size = std::min<size_t>(7, input.size() - offset);
        const std::span<const std::byte> chunk(input.data() + offset, chunk_size);
        const DecodeReport feed_report = decoder.feed(chunk);
        if (!feed_report.ok()) {
            feed_failed = true;
            break;
        }
        offset += chunk_size;
    }

    const DecodeReport streamed = feed_failed ? decoder.report() : decoder.finish();
    if (one_shot.ok()) {
        expect_true(streamed.ok(), "chunked mutation must preserve successful decode");
        if (streamed.ok()) {
            validate_successful_table(streamed, streamed_table, options,
                                      "chunked mutated stream");
            expect_true(streamed_table.rows().size() == one_shot_table.rows().size(),
                        "chunked/one-shot row count parity");
            const size_t common = std::min(streamed_table.rows().size(),
                                           one_shot_table.rows().size());
            for (size_t index = 0; index < common; ++index) {
                expect_true(streamed_table.rows()[index].address ==
                                one_shot_table.rows()[index].address &&
                            streamed_table.rows()[index].line ==
                                one_shot_table.rows()[index].line &&
                            streamed_table.rows()[index].file ==
                                one_shot_table.rows()[index].file &&
                            streamed_table.rows()[index].column ==
                                one_shot_table.rows()[index].column &&
                            streamed_table.rows()[index].flags ==
                                one_shot_table.rows()[index].flags,
                            "chunked/one-shot row parity");
            }
        }
    } else {
        expect_true(!streamed.ok(), "chunked mutation must reject same malformed stream");
    }

    (void)case_id;
}

void expect_error_code(const Bytes& input, ErrorCode expected, std::string_view name) {
    LineTable table(4U * 1024U * 1024U);
    DecodeOptions options;
    options.limits.max_steps = 100'000;
    options.limits.max_memory_bytes = 4U * 1024U * 1024U;
    const DecodeReport report = lineflow::decode_line_table(input, table, options);
    expect_true(report.code == expected, name);
    if (report.code != expected) {
        std::cerr << "  expected=" << static_cast<int>(expected)
                  << " actual=" << static_cast<int>(report.code)
                  << " message=" << report.message << '\n';
    }
}

void append_mutation_cases(std::vector<Bytes>& corpus, const Bytes& seed) {
    corpus.push_back(seed);

    const uint8_t bit_masks[] = {0x01U, 0x02U, 0x04U, 0x08U, 0x10U, 0x20U, 0x40U, 0x80U};
    for (size_t position = 0; position < seed.size(); ++position) {
        for (uint8_t mask : bit_masks) {
            Bytes mutated = seed;
            mutated[position] = static_cast<std::byte>(
                static_cast<uint8_t>(mutated[position]) ^ mask);
            corpus.push_back(std::move(mutated));
        }
    }

    const uint8_t replacements[] = {0x00U, 0x01U, 0x02U, 0x7fU, 0x80U, 0xffU};
    for (size_t position = 0; position < seed.size(); ++position) {
        for (uint8_t value : replacements) {
            Bytes mutated = seed;
            mutated[position] = static_cast<std::byte>(value);
            corpus.push_back(std::move(mutated));
        }
    }

    const uint8_t insertions[] = {0x00U, 0x01U, 0x7fU, 0x80U, 0xffU};
    for (size_t position = 0; position <= seed.size(); ++position) {
        for (uint8_t value : insertions) {
            Bytes mutated = seed;
            mutated.insert(mutated.begin() + static_cast<ptrdiff_t>(position),
                           static_cast<std::byte>(value));
            corpus.push_back(std::move(mutated));
        }
    }

    for (size_t position = 0; position < seed.size(); ++position) {
        Bytes mutated = seed;
        mutated.erase(mutated.begin() + static_cast<ptrdiff_t>(position));
        corpus.push_back(std::move(mutated));
    }

    const Bytes attacks[] = {
        long_uleb_attack(2, 256),
        long_uleb_attack(3, 256),
        long_uleb_attack(4, 128),
        huge_extended_length_attack(),
        unclosed_extended_attack(),
        address_wrap_attack(),
        line_wrap_attack(),
    };
    for (const Bytes& attack : attacks) {
        Bytes appended = seed;
        appended.insert(appended.end(), attack.begin(), attack.end());
        corpus.push_back(std::move(appended));
        corpus.push_back(attack);
    }
}

Bytes random_mutation(const Bytes& seed, std::mt19937& random) {
    Bytes mutated = seed;
    std::uniform_int_distribution<size_t> position_distribution(0, mutated.size());
    std::uniform_int_distribution<unsigned> operation_distribution(0, 3);
    std::uniform_int_distribution<unsigned> byte_distribution(0, 255);

    const unsigned edits = 1U + static_cast<unsigned>(random() % 5U);
    for (unsigned edit = 0; edit < edits; ++edit) {
        const unsigned operation = operation_distribution(random);
        if (operation == 0 && !mutated.empty()) {
            const size_t position = position_distribution(random) % mutated.size();
            mutated[position] = static_cast<std::byte>(byte_distribution(random));
        } else if (operation == 1) {
            const size_t position = position_distribution(random) % (mutated.size() + 1);
            mutated.insert(mutated.begin() + static_cast<ptrdiff_t>(position),
                           static_cast<std::byte>(byte_distribution(random)));
        } else if (operation == 2 && !mutated.empty()) {
            const size_t position = position_distribution(random) % mutated.size();
            mutated.erase(mutated.begin() + static_cast<ptrdiff_t>(position));
        } else if (!mutated.empty()) {
            const size_t position = position_distribution(random) % mutated.size();
            mutated[position] = static_cast<std::byte>(
                static_cast<uint8_t>(mutated[position]) ^
                static_cast<uint8_t>(byte_distribution(random)));
        }
    }
    return mutated;
}

}  // namespace

int main() {
    const Bytes seed_full = seed_full_program();
    const Bytes seed_compact = seed_compact_million_style(128);
    const Bytes seed_address4 = seed_address4_extremes();

    expect_error_code(long_uleb_attack(2, 1000), ErrorCode::MalformedLeb128,
                      "mutation: thousand-byte ULEB shift");
    expect_error_code(long_uleb_attack(3, 1000), ErrorCode::MalformedLeb128,
                      "mutation: thousand-byte SLEB shift");
    expect_error_code(huge_extended_length_attack(), ErrorCode::ExtendedLength,
                      "mutation: enormous extended sequence length");
    expect_error_code(unclosed_extended_attack(), ErrorCode::TruncatedInput,
                      "mutation: unclosed extended opcode payload");
    expect_error_code(address_wrap_attack(), ErrorCode::IntegerOverflow,
                      "mutation: address advance wraparound");
    expect_error_code(line_wrap_attack(), ErrorCode::IntegerOverflow,
                      "mutation: line advance wraparound");

    {
        const Bytes memory_attack = memory_bomb_attack(200'000U);
        LineTable table(128U * 1024U);
        DecodeOptions options;
        options.limits.max_steps = 1'000'000U;
        options.limits.max_memory_bytes = 128U * 1024U;
        const DecodeReport report = lineflow::decode_line_table(memory_attack, table, options);
        expect_true(report.code == ErrorCode::MemoryQuotaExceeded,
                    "mutation: output table memory bomb circuit breaker");
        expect_true(table.rows().size() <= 4096U, "mutation: bounded table rows");
    }

    std::vector<Bytes> corpus;
    append_mutation_cases(corpus, seed_full);
    append_mutation_cases(corpus, seed_compact);
    append_mutation_cases(corpus, seed_address4);

    std::mt19937 random(0x51A7F10U);
    for (uint32_t index = 0; index < 4000; ++index) {
        const Bytes& seed = (index % 3U == 0U) ? seed_full
                                              : (index % 3U == 1U ? seed_compact
                                                                  : seed_address4);
        corpus.push_back(random_mutation(seed, random));
    }

    std::cout << "Mutation corpus size: " << corpus.size() << '\n';
    for (size_t index = 0; index < corpus.size(); ++index) {
        check_input_pair(corpus[index], static_cast<uint64_t>(index));
    }

    std::cout << "Mutation regression cases: " << g_case_count << " checked, "
              << g_failure_count << " failed\n";
    if (g_failure_count != 0) {
        return 1;
    }
    std::cout << "Mutation instruction regression passed without sanitizer or invariant failures\n";
    return 0;
}
