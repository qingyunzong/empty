#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "zstd_lite/bitstream.hpp"
#include "zstd_lite/fse.hpp"
#include "zstd_lite/sequence.hpp"
#include "zstd_lite/xxhash64.hpp"
#include "zstd_lite/zstd_lite.hpp"

namespace {

int g_checks = 0;
int g_failures = 0;

void record(bool condition, const char* expression, const char* file, int line) {
    g_checks += 1;
    if (!condition) {
        std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
        g_failures += 1;
    }
}

#define CHECK(expression) record((expression), #expression, __FILE__, __LINE__)

void put_le24(std::vector<std::uint8_t>& output, std::uint32_t value) {
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
}

void put_le32(std::vector<std::uint8_t>& output, std::uint32_t value) {
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
}

std::uint32_t read_le32(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8U) |
           (static_cast<std::uint32_t>(data[2]) << 16U) |
           (static_cast<std::uint32_t>(data[3]) << 24U);
}

std::vector<std::uint8_t> lcg_bytes(std::size_t size, std::uint32_t seed,
                                    unsigned alphabet_bits = 8) {
    std::vector<std::uint8_t> data(size);
    std::uint32_t state = seed;
    const unsigned limit = 1U << alphabet_bits;
    for (std::size_t i = 0; i < size; ++i) {
        state = state * 1664525U + 1013904223U;
        data[i] = static_cast<std::uint8_t>((state >> 24U) & (limit - 1U));
    }
    return data;
}

// Matches the generation formula used for the embedded Huffman test vectors.
std::vector<std::uint8_t> alphabet_bytes(std::size_t size) {
    std::vector<std::uint8_t> data(size);
    std::uint32_t state = static_cast<std::uint32_t>(size) * 2654435761U;
    const char* alphabet = "abcdefgh";
    for (std::size_t i = 0; i < size; ++i) {
        state = state * 1664525U + 1013904223U;
        data[i] = static_cast<std::uint8_t>(alphabet[(state >> 24U) & 7U]);
    }
    return data;
}

std::vector<std::uint8_t> repeat_text(const std::string& unit,
                                      std::size_t count) {
    std::vector<std::uint8_t> data;
    data.reserve(unit.size() * count);
    for (std::size_t i = 0; i < count; ++i) {
        data.insert(data.end(), unit.begin(), unit.end());
    }
    return data;
}

void test_xxhash64() {
    CHECK(zstd_lite::xxhash64(nullptr, 0) == 0xEF46DB3751D8E999ULL);
    const std::string abc = "abc";
    CHECK(zstd_lite::xxhash64(abc.data(), abc.size()) ==
          0x44BC2CF5AD770999ULL);

    std::vector<std::uint8_t> bytes = lcg_bytes(1000, 7U);
    const std::uint64_t one_shot =
        zstd_lite::xxhash64(bytes.data(), bytes.size());
    zstd_lite::XxHash64 incremental;
    incremental.update(bytes.data(), 13);
    incremental.update(bytes.data() + 13, 100);
    incremental.update(bytes.data() + 113, bytes.size() - 113);
    CHECK(incremental.digest() == one_shot);
}

void test_bitstreams() {
    zstd_lite::bits::ForwardBitWriter writer;
    writer.write(5U, 4);
    writer.write(0x1FFFFU, 17);
    writer.write(3U, 2);
    writer.write(0U, 0);
    const std::vector<std::uint8_t> bytes = writer.take();
    zstd_lite::bits::ForwardBitReader reader(bytes.data(), bytes.size());
    std::uint32_t value = 0;
    CHECK(reader.read(4, value) && value == 5U);
    CHECK(reader.read(17, value) && value == 0x1FFFFU);
    CHECK(reader.read(2, value) && value == 3U);
    CHECK(reader.bit_position() == 23U);
    CHECK(reader.byte_position() == 3U);

    zstd_lite::bits::BackwardBitWriter backward;
    const std::uint32_t values[] = {9U, 1U, 0x3F3U, 2U, 0U};
    const unsigned widths[] = {4U, 1U, 10U, 2U, 0U};
    unsigned total_width = 0;
    for (std::size_t i = 0; i < 5U; ++i) {
        backward.write(values[i], widths[i]);
        total_width += widths[i];
    }
    const std::vector<std::uint8_t> stream = backward.finish();
    CHECK(!stream.empty());
    CHECK(stream.back() != 0U);
    zstd_lite::bits::BackwardBitReader reverse;
    zstd_lite::Error error;
    CHECK(reverse.init(stream.data(), stream.size() - 1U, 0U, &error));
    for (std::size_t i = 0; i < 5U; ++i) {
        CHECK(reverse.read(widths[i], value));
        CHECK(value == values[i]);
    }
    CHECK(reverse.remaining_bits() == 0U);
    CHECK(total_width == 17U);

    zstd_lite::bits::BackwardBitWriter empty;
    const std::vector<std::uint8_t> empty_stream = empty.finish();
    CHECK(empty_stream.size() == 1U);
    CHECK(empty_stream[0] == 0x01U);
}

void test_fse_normalization() {
    std::uint32_t counts[8] = {100000U, 5000U, 1U, 0U, 3U, 0U, 0U, 0U};
    std::vector<std::int16_t> norm;
    zstd_lite::Error error;
    CHECK(zstd_lite::fse::normalize_counts(counts, 7, 6, norm, &error));
    CHECK(!norm.empty());
    bool saw_low_probability = false;
    std::uint64_t sum = 0;
    for (std::int16_t value : norm) {
        if (value == -1) {
            saw_low_probability = true;
        }
        sum += value < 0 ? 1U : static_cast<std::uint64_t>(value);
    }
    CHECK(saw_low_probability);
    CHECK(sum == 64U);

    std::vector<std::int16_t> low = {31, -1};
    zstd_lite::fse::Table table;
    CHECK(zstd_lite::fse::build_table(low, 1, 5, table, &error));
    CHECK(table.entries.size() == 32U);
    CHECK(table.entries[31].symbol == 1U);
    CHECK(table.entries[0].symbol == 0U);

    std::vector<std::int16_t> bad = {15, 15};
    CHECK(!zstd_lite::fse::build_table(bad, 1, 5, table, &error));
    std::vector<std::int16_t> bad2 = {16, 17};
    CHECK(!zstd_lite::fse::build_table(bad2, 1, 5, table, &error));

    const zstd_lite::fse::Table& literals =
        zstd_lite::fse::predefined_literal_length_table();
    const zstd_lite::fse::Table& offsets =
        zstd_lite::fse::predefined_offset_table();
    const zstd_lite::fse::Table& matches =
        zstd_lite::fse::predefined_match_length_table();
    CHECK(literals.accuracy_log == 6U && literals.entries.size() == 64U);
    CHECK(offsets.accuracy_log == 5U && offsets.entries.size() == 32U);
    CHECK(matches.accuracy_log == 6U && matches.entries.size() == 64U);
    CHECK(literals.entries[63].symbol == 32U);
    CHECK(literals.entries[62].symbol == 33U);
    CHECK(literals.entries[61].symbol == 34U);
    CHECK(literals.entries[60].symbol == 35U);
    CHECK(offsets.entries[31].symbol == 24U);
    CHECK(offsets.entries[27].symbol == 28U);
}

void test_ncount_roundtrip() {
    const std::vector<std::int16_t> norms[] = {
        {1, 0, 0, 0, 0, 1, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
         0, 0, 0, 0, 0, 0, 0, 0, 0, 23},
        {16, 8, 8},
        {31, -1},
        {1, 1, 1, 1, 28},
    };
    const unsigned logs[] = {5, 5, 5, 5};
    for (std::size_t test = 0; test < 4U; ++test) {
        const std::vector<std::int16_t>& norm = norms[test];
        const unsigned max_symbol = static_cast<unsigned>(norm.size() - 1U);
        zstd_lite::bits::ForwardBitWriter writer;
        zstd_lite::Error error;
        CHECK(zstd_lite::fse::write_normalized_counts(
            norm, max_symbol, logs[test], writer, &error));
        const std::vector<std::uint8_t> bytes = writer.take();
        std::size_t offset = 0;
        std::vector<std::int16_t> parsed;
        unsigned parsed_log = 0;
        zstd_lite::fse::Table table;
        CHECK(zstd_lite::fse::read_normalized_counts(
            bytes.data(), bytes.size(), offset, max_symbol, 9, 5, parsed,
            parsed_log, &table, &error));
        CHECK(offset == bytes.size());
        CHECK(parsed_log == logs[test]);
        CHECK(parsed.size() == norm.size());
        for (std::size_t i = 0; i < norm.size(); ++i) {
            CHECK(parsed[i] == norm[i]);
        }
        CHECK(table.entries.size() == (1U << logs[test]));
    }

    std::vector<std::int16_t> norm = {16, 8, 8};
    zstd_lite::bits::ForwardBitWriter writer;
    zstd_lite::Error error;
    CHECK(zstd_lite::fse::write_normalized_counts(norm, 2, 5, writer, &error));
    const std::vector<std::uint8_t> bytes = writer.take();
    std::size_t offset = 0;
    std::vector<std::int16_t> parsed;
    unsigned parsed_log = 0;
    CHECK(!zstd_lite::fse::read_normalized_counts(
        bytes.data(), bytes.size(), offset, 1, 9, 5, parsed, parsed_log,
        nullptr, &error));

    const std::uint8_t truncated[] = {0x00};
    offset = 0;
    CHECK(!zstd_lite::fse::read_normalized_counts(
        truncated, 1, offset, 35, 9, 5, parsed, parsed_log, nullptr, &error));
}

void test_fse_state_roundtrip() {
    std::uint32_t counts[8] = {50, 30, 20, 10, 4, 2, 1, 1};
    std::vector<std::int16_t> norm;
    zstd_lite::Error error;
    CHECK(zstd_lite::fse::normalize_counts(counts, 7, 6, norm, &error));
    zstd_lite::fse::Table table;
    CHECK(zstd_lite::fse::build_table(
        norm, static_cast<unsigned>(norm.size() - 1U), 6, table, &error));

    std::vector<std::uint8_t> symbols;
    for (unsigned symbol = 0; symbol < 8U; ++symbol) {
        if (table.has_symbol(symbol)) {
            symbols.push_back(static_cast<std::uint8_t>(symbol));
        }
    }
    std::vector<std::uint8_t> sequence;
    for (std::size_t i = 0; i < 60U; ++i) {
        sequence.push_back(symbols[(i * 7U + 3U) % symbols.size()]);
    }
    zstd_lite::seq::StatePlan plan;
    CHECK(zstd_lite::seq::plan_states(table, sequence, plan, &error));

    zstd_lite::bits::BackwardBitWriter writer;
    writer.write(plan.initial_state, table.accuracy_log);
    for (std::size_t i = 0; i + 1U < sequence.size(); ++i) {
        writer.write(plan.transition_value[i], plan.transition_bits[i]);
    }
    const std::vector<std::uint8_t> stream = writer.finish();
    zstd_lite::bits::BackwardBitReader reader;
    CHECK(reader.init(stream.data(), stream.size() - 1U, 0U, &error));
    std::uint32_t state = 0;
    CHECK(reader.read(table.accuracy_log, state));
    CHECK(state == plan.initial_state);
    for (std::size_t i = 0; i < sequence.size(); ++i) {
        CHECK(table.entries[state].symbol == sequence[i]);
        if (i + 1U < sequence.size()) {
            std::uint32_t add = 0;
            CHECK(reader.read(table.entries[state].num_bits, add));
            state = static_cast<std::uint32_t>(table.entries[state].base) + add;
        }
    }
    CHECK(reader.remaining_bits() == 0U);
}

void test_sequence_codes() {
    for (std::uint32_t value = 0; value <= 5000U; ++value) {
        unsigned symbol = 0;
        std::uint32_t extra = 0;
        unsigned extra_bits = 0;
        CHECK(zstd_lite::seq::literal_code(value, symbol, extra, extra_bits));
        const zstd_lite::seq::Baseline baseline =
            zstd_lite::seq::literal_baseline(symbol);
        CHECK(baseline.value + extra == value);
        CHECK(baseline.extra_bits == extra_bits);
    }
    for (std::uint32_t value = 3; value <= 5000U; ++value) {
        unsigned symbol = 0;
        std::uint32_t extra = 0;
        unsigned extra_bits = 0;
        CHECK(zstd_lite::seq::match_code(value, symbol, extra, extra_bits));
        const zstd_lite::seq::Baseline baseline =
            zstd_lite::seq::match_baseline(symbol);
        CHECK(baseline.value + extra == value);
        CHECK(baseline.extra_bits == extra_bits);
    }
    for (std::uint32_t offset = 1; offset <= 5000U; ++offset) {
        unsigned symbol = 0;
        std::uint32_t extra = 0;
        unsigned extra_bits = 0;
        CHECK(zstd_lite::seq::new_offset_code(offset, symbol, extra,
                                              extra_bits));
        const zstd_lite::seq::Baseline baseline =
            zstd_lite::seq::offset_baseline(symbol);
        CHECK(baseline.value + extra == offset);
    }
}

void test_repeat_offsets() {
    zstd_lite::seq::RepeatOffsets offsets;
    CHECK(offsets.r1 == 1U && offsets.r2 == 4U && offsets.r3 == 8U);

    CHECK(zstd_lite::seq::resolve_repeat_code(1, 7, offsets) == 1U);
    CHECK(offsets.r1 == 1U && offsets.r2 == 4U && offsets.r3 == 8U);
    CHECK(zstd_lite::seq::resolve_repeat_code(2, 7, offsets) == 4U);
    CHECK(offsets.r1 == 4U && offsets.r2 == 1U && offsets.r3 == 8U);
    CHECK(zstd_lite::seq::resolve_repeat_code(3, 7, offsets) == 8U);
    CHECK(offsets.r1 == 8U && offsets.r2 == 4U && offsets.r3 == 1U);

    zstd_lite::seq::RepeatOffsets special;
    special.r1 = 10U;
    special.r2 = 7U;
    special.r3 = 4U;
    CHECK(zstd_lite::seq::resolve_repeat_code(1, 0, special) == 7U);
    CHECK(special.r1 == 7U && special.r2 == 10U && special.r3 == 4U);
    zstd_lite::seq::RepeatOffsets special2;
    special2.r1 = 10U;
    special2.r2 = 7U;
    special2.r3 = 4U;
    CHECK(zstd_lite::seq::resolve_repeat_code(2, 0, special2) == 4U);
    CHECK(special2.r1 == 4U && special2.r2 == 10U && special2.r3 == 7U);
    zstd_lite::seq::RepeatOffsets special3;
    special3.r1 = 10U;
    special3.r2 = 7U;
    special3.r3 = 4U;
    CHECK(zstd_lite::seq::resolve_repeat_code(3, 0, special3) == 9U);
    CHECK(special3.r1 == 9U && special3.r2 == 10U && special3.r3 == 7U);

    zstd_lite::seq::RepeatOffsets encoder;
    encoder.r1 = 10U;
    encoder.r2 = 7U;
    encoder.r3 = 4U;
    zstd_lite::seq::OffsetCode code =
        zstd_lite::seq::encode_offset(9U, 0, encoder);
    CHECK(code.is_repeat);
    CHECK(code.symbol == 1U && code.extra == 1U);
    CHECK(encoder.r1 == 9U);
}

std::vector<std::uint8_t> raw_literal_header(std::size_t size) {
    std::vector<std::uint8_t> header;
    if (size <= 31U) {
        header.push_back(static_cast<std::uint8_t>(size << 3U));
    } else if (size <= 4095U) {
        const std::uint32_t value = static_cast<std::uint32_t>(size);
        header.push_back(static_cast<std::uint8_t>(((value & 0x0FU) << 4U) |
                                                   0x04U));
        header.push_back(static_cast<std::uint8_t>(value >> 4U));
    } else {
        const std::uint32_t value = static_cast<std::uint32_t>(size);
        header.push_back(static_cast<std::uint8_t>(((value & 0x0FU) << 4U) |
                                                   0x0CU));
        header.push_back(static_cast<std::uint8_t>((value >> 4U) & 0xFFU));
        header.push_back(static_cast<std::uint8_t>(value >> 12U));
    }
    return header;
}

struct TestSequence {
    std::uint32_t literal_length;
    std::uint32_t match_length;
    std::uint32_t offset;
};

std::vector<std::uint8_t> make_predefined_payload(
    const std::vector<std::uint8_t>& literals,
    const std::vector<TestSequence>& sequences) {
    std::vector<std::uint8_t> payload;
    const std::vector<std::uint8_t> literal_header =
        raw_literal_header(literals.size());
    payload.insert(payload.end(), literal_header.begin(), literal_header.end());
    payload.insert(payload.end(), literals.begin(), literals.end());
    payload.push_back(static_cast<std::uint8_t>(sequences.size()));
    payload.push_back(0x00U);

    std::vector<std::uint8_t> literal_symbols;
    std::vector<std::uint8_t> match_symbols;
    std::vector<std::uint8_t> offset_symbols;
    std::vector<std::uint32_t> literal_extra;
    std::vector<std::uint32_t> match_extra;
    std::vector<std::uint32_t> offset_extra;
    std::vector<unsigned> literal_bits;
    std::vector<unsigned> match_bits;
    std::vector<unsigned> offset_bits;
    zstd_lite::seq::RepeatOffsets repeats;
    for (const TestSequence& sequence : sequences) {
        unsigned symbol = 0;
        std::uint32_t extra = 0;
        unsigned extra_bits = 0;
        CHECK(zstd_lite::seq::literal_code(sequence.literal_length, symbol,
                                           extra, extra_bits));
        literal_symbols.push_back(static_cast<std::uint8_t>(symbol));
        literal_extra.push_back(extra);
        literal_bits.push_back(extra_bits);
        CHECK(zstd_lite::seq::match_code(sequence.match_length, symbol, extra,
                                         extra_bits));
        match_symbols.push_back(static_cast<std::uint8_t>(symbol));
        match_extra.push_back(extra);
        match_bits.push_back(extra_bits);
        const zstd_lite::seq::OffsetCode code = zstd_lite::seq::encode_offset(
            sequence.offset, sequence.literal_length, repeats);
        CHECK(code.symbol <= zstd_lite::seq::kOffsetMaxSymbol);
        offset_symbols.push_back(static_cast<std::uint8_t>(code.symbol));
        offset_extra.push_back(code.extra);
        offset_bits.push_back(code.extra_bits);
    }

    zstd_lite::Error error;
    zstd_lite::seq::StatePlan literal_plan;
    zstd_lite::seq::StatePlan offset_plan;
    zstd_lite::seq::StatePlan match_plan;
    CHECK(zstd_lite::seq::plan_states(
        zstd_lite::fse::predefined_literal_length_table(), literal_symbols,
        literal_plan, &error));
    CHECK(zstd_lite::seq::plan_states(
        zstd_lite::fse::predefined_offset_table(), offset_symbols, offset_plan,
        &error));
    CHECK(zstd_lite::seq::plan_states(
        zstd_lite::fse::predefined_match_length_table(), match_symbols,
        match_plan, &error));

    zstd_lite::bits::BackwardBitWriter writer;
    writer.write(literal_plan.initial_state, 6U);
    writer.write(offset_plan.initial_state, 5U);
    writer.write(match_plan.initial_state, 6U);
    for (std::size_t index = 0; index < sequences.size(); ++index) {
        writer.write(offset_extra[index], offset_bits[index]);
        writer.write(match_extra[index], match_bits[index]);
        writer.write(literal_extra[index], literal_bits[index]);
        if (index + 1U < sequences.size()) {
            writer.write(literal_plan.transition_value[index],
                         literal_plan.transition_bits[index]);
            writer.write(match_plan.transition_value[index],
                         match_plan.transition_bits[index]);
            writer.write(offset_plan.transition_value[index],
                         offset_plan.transition_bits[index]);
        }
    }
    const std::vector<std::uint8_t> stream = writer.finish();
    payload.insert(payload.end(), stream.begin(), stream.end());
    return payload;
}

std::vector<std::uint8_t> wrap_single_compressed_block(
    const std::vector<std::uint8_t>& payload, std::uint32_t content_size) {
    std::vector<std::uint8_t> frame;
    put_le32(frame, zstd_lite::kZstdMagic);
    frame.push_back(0xA0U);
    put_le32(frame, content_size);
    const std::uint32_t header =
        1U | (2U << 1U) |
        (static_cast<std::uint32_t>(payload.size()) << 3U);
    put_le24(frame, header);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

void test_crafted_ll0_repeat() {
    const std::vector<std::uint8_t> literals = {'a', 'b', 'c'};
    const std::vector<TestSequence> sequences = {{3, 3, 3}, {0, 3, 2}};
    const std::vector<std::uint8_t> payload =
        make_predefined_payload(literals, sequences);
    const std::vector<std::uint8_t> frame =
        wrap_single_compressed_block(payload, 9);

    std::vector<std::uint8_t> output;
    zstd_lite::Error error;
    CHECK(zstd_lite::decompress(frame.data(), frame.size(), output,
                                zstd_lite::DecompressOptions(), &error));
    const std::vector<std::uint8_t> expected = {'a', 'b', 'c', 'a', 'b',
                                                'c', 'b', 'c', 'b'};
    CHECK(output == expected);
}

void test_crafted_bad_offset() {
    const std::vector<std::uint8_t> literals = {'a', 'b', 'c'};
    const std::vector<TestSequence> sequences = {{3, 3, 100}};
    const std::vector<std::uint8_t> payload =
        make_predefined_payload(literals, sequences);
    const std::vector<std::uint8_t> frame =
        wrap_single_compressed_block(payload, 6);
    std::vector<std::uint8_t> output;
    zstd_lite::Error error;
    CHECK(!zstd_lite::decompress(frame.data(), frame.size(), output,
                                 zstd_lite::DecompressOptions(), &error));
}

void test_crafted_bad_fse_log() {
    std::vector<std::uint8_t> payload;
    payload.push_back(0x00U);
    payload.push_back(0x01U);
    payload.push_back(0x94U);
    payload.push_back(0x0FU);
    payload.push_back(0x00U);
    payload.push_back(0x00U);
    const std::vector<std::uint8_t> frame =
        wrap_single_compressed_block(payload, 3);
    std::vector<std::uint8_t> output;
    zstd_lite::Error error;
    CHECK(!zstd_lite::decompress(frame.data(), frame.size(), output,
                                 zstd_lite::DecompressOptions(), &error));
}

std::size_t first_block_header_offset(const std::vector<std::uint8_t>& frame) {
    if (frame.size() < 5U) {
        return frame.size();
    }
    const std::uint8_t descriptor = frame[4];
    std::size_t offset = 5;
    if ((descriptor & 0x20U) == 0U) {
        offset += 1U;
    }
    const unsigned dict_flag = descriptor & 0x03U;
    if (dict_flag != 0U) {
        offset += static_cast<std::size_t>(1U) << (dict_flag - 1U);
    }
    std::size_t fcs_size = static_cast<std::size_t>(1U) << (descriptor >> 6U);
    if (fcs_size == 1U && (descriptor & 0x20U) == 0U) {
        fcs_size = 0;
    }
    offset += fcs_size;
    return offset;
}

std::vector<unsigned> block_types(const std::vector<std::uint8_t>& frame) {
    std::vector<unsigned> types;
    std::size_t offset = first_block_header_offset(frame);
    bool last = false;
    while (!last && offset + 3U <= frame.size()) {
        const std::uint32_t header =
            static_cast<std::uint32_t>(frame[offset]) |
            (static_cast<std::uint32_t>(frame[offset + 1U]) << 8U) |
            (static_cast<std::uint32_t>(frame[offset + 2U]) << 16U);
        offset += 3U;
        last = (header & 1U) != 0;
        const unsigned type = (header >> 1U) & 3U;
        const std::size_t size = header >> 3U;
        types.push_back(type);
        if (type == 1U) {
            offset += 1U;
        } else {
            offset += size;
        }
    }
    return types;
}

void check_roundtrip(const std::vector<std::uint8_t>& source,
                     const zstd_lite::CompressOptions& options,
                     const char* label) {
    std::vector<std::uint8_t> compressed;
    zstd_lite::Error error;
    CHECK(zstd_lite::compress(source.data(), source.size(), compressed,
                              options, &error));
    CHECK(compressed.size() >= 8U);
    CHECK(read_le32(compressed.data()) == zstd_lite::kZstdMagic);
    std::vector<std::uint8_t> restored;
    CHECK(zstd_lite::decompress(compressed.data(), compressed.size(), restored,
                                zstd_lite::DecompressOptions(), &error));
    CHECK(restored.size() == source.size());
    CHECK(source.empty() ||
          std::memcmp(restored.data(), source.data(), source.size()) == 0);
    if (std::strcmp(label, "corpus") == 0) {
        (void)block_types(compressed);
    }
}

void test_frame_roundtrips() {
    const std::string phrase = "the quick brown fox jumps over the lazy dog. ";
    std::vector<std::vector<std::uint8_t>> corpus;
    corpus.push_back(std::vector<std::uint8_t>());
    corpus.push_back(std::vector<std::uint8_t>{0x00U});
    corpus.push_back(std::vector<std::uint8_t>{0xFFU});
    corpus.push_back(std::vector<std::uint8_t>{1U, 2U, 3U});
    corpus.push_back(std::vector<std::uint8_t>(255U, 0U));
    corpus.push_back(std::vector<std::uint8_t>(256U, 0U));
    corpus.push_back(std::vector<std::uint8_t>(4096U, 0U));
    corpus.push_back(repeat_text(phrase, 300U));
    corpus.push_back(lcg_bytes(1000U, 11U));
    corpus.push_back(lcg_bytes(200000U, 123U));

    std::vector<std::uint8_t> mixed;
    for (unsigned section = 0; section < 12U; ++section) {
        if (section % 3U == 0U) {
            mixed.insert(mixed.end(), 2000U, 0U);
        } else if (section % 3U == 1U) {
            const std::vector<std::uint8_t> part = repeat_text(phrase, 40U);
            mixed.insert(mixed.end(), part.begin(), part.end());
        } else {
            const std::vector<std::uint8_t> part = lcg_bytes(3000U, section);
            mixed.insert(mixed.end(), part.begin(), part.end());
        }
    }
    corpus.push_back(mixed);

    for (const std::vector<std::uint8_t>& source : corpus) {
        zstd_lite::CompressOptions options;
        options.checksum = true;
        options.block_size = 65536U;
        check_roundtrip(source, options, "corpus");
        options.checksum = false;
        options.block_size = 1024U;
        check_roundtrip(source, options, "corpus");
        options.checksum = true;
        options.block_size = 131072U;
        check_roundtrip(source, options, "corpus");
    }

    std::vector<std::uint8_t> zero_types;
    std::vector<std::uint8_t> random_types;
    std::vector<std::uint8_t> text_types;
    {
        std::vector<std::uint8_t> compressed;
        zstd_lite::Error error;
        const std::vector<std::uint8_t> zeros(100000U, 0U);
        CHECK(zstd_lite::compress(zeros.data(), zeros.size(), compressed,
                                  zstd_lite::CompressOptions(), &error));
        zero_types = std::vector<std::uint8_t>();
        for (unsigned type : block_types(compressed)) {
            zero_types.push_back(static_cast<std::uint8_t>(type));
        }
        const std::vector<std::uint8_t> random = lcg_bytes(100000U, 99U);
        CHECK(zstd_lite::compress(random.data(), random.size(), compressed,
                                  zstd_lite::CompressOptions(), &error));
        random_types.clear();
        for (unsigned type : block_types(compressed)) {
            random_types.push_back(static_cast<std::uint8_t>(type));
        }
        const std::vector<std::uint8_t> text = repeat_text(phrase, 3000U);
        CHECK(zstd_lite::compress(text.data(), text.size(), compressed,
                                  zstd_lite::CompressOptions(), &error));
        text_types.clear();
        for (unsigned type : block_types(compressed)) {
            text_types.push_back(static_cast<std::uint8_t>(type));
        }
    }
    CHECK(std::find(zero_types.begin(), zero_types.end(), 1U) !=
          zero_types.end());
    CHECK(std::find(random_types.begin(), random_types.end(), 0U) !=
          random_types.end());
    CHECK(std::find(text_types.begin(), text_types.end(), 2U) !=
          text_types.end());
}

void test_large_window_path() {
    const std::vector<std::uint8_t> source(8U * 1024U * 1024U + 1U, 0U);
    zstd_lite::CompressOptions options;
    options.checksum = true;
    check_roundtrip(source, options, "large");
    std::vector<std::uint8_t> compressed;
    zstd_lite::Error error;
    CHECK(zstd_lite::compress(source.data(), source.size(), compressed,
                              options, &error));
    const std::uint8_t descriptor = compressed[4];
    CHECK((descriptor & 0x20U) == 0U);
}

void test_interop_vectors() {
    static const std::uint8_t predefined_frame[] = {
        0x28, 0xb5, 0x2f, 0xfd, 0x60, 0xbc, 0x33, 0xc5, 0x01, 0x00, 0xc4, 0x02,
        0x74, 0x68, 0x65, 0x20, 0x71, 0x75, 0x69, 0x63, 0x6b, 0x20, 0x62, 0x72,
        0x6f, 0x77, 0x6e, 0x20, 0x66, 0x6f, 0x78, 0x20, 0x6a, 0x75, 0x6d, 0x70,
        0x73, 0x20, 0x6f, 0x76, 0x65, 0x72, 0x20, 0x74, 0x68, 0x65, 0x20, 0x6c,
        0x61, 0x7a, 0x79, 0x20, 0x64, 0x6f, 0x67, 0x2e, 0x02, 0x00, 0x88, 0x14,
        0x2a, 0x0e, 0x18, 0xc2, 0x2c, 0x03,
    };
    static const std::uint8_t huffman_one_stream[] = {
        0x28, 0xb5, 0x2f, 0xfd, 0x20, 0x60, 0x8d, 0x01, 0x00, 0x02, 0x46, 0x0b,
        0x07, 0xf0, 0x0d, 0x99, 0x99, 0x39, 0x9f, 0x7b, 0x1b, 0x66, 0x29, 0xfb,
        0xaf, 0xbd, 0x97, 0xa1, 0xea, 0x07, 0xc8, 0xee, 0x6f, 0x52, 0x70, 0xb8,
        0xed, 0x4f, 0xa1, 0x1d, 0xb0, 0x7c, 0x61, 0x1f, 0x68, 0x69, 0x0f, 0x46,
        0x63, 0x06, 0x6d, 0x9a, 0x0d, 0x57, 0x88, 0x99, 0x01, 0x00,
    };
    static const std::uint8_t huffman_four_streams[] = {
        0x28, 0xb5, 0x2f, 0xfd, 0x60, 0x2c, 0x00, 0x65, 0x04, 0x00, 0x36, 0x91,
        0x1d, 0x07, 0xf0, 0x0d, 0x99, 0x99, 0x39, 0x9f, 0x7b, 0x1a, 0x00, 0x1a,
        0x00, 0x1a, 0x00, 0xa2, 0x29, 0x6b, 0x63, 0x62, 0xe8, 0xaa, 0xb3, 0x23,
        0x46, 0x77, 0xd6, 0x04, 0xb1, 0x3c, 0xe6, 0xb8, 0x62, 0x02, 0x70, 0x52,
        0x7c, 0x88, 0x24, 0x0c, 0x9a, 0x45, 0x31, 0x49, 0x2f, 0x7c, 0x92, 0x3d,
        0x13, 0x31, 0x14, 0x20, 0xb2, 0x12, 0xbc, 0x13, 0x53, 0xce, 0x36, 0x68,
        0xb2, 0x7a, 0xbe, 0x30, 0xcf, 0x5b, 0xa3, 0xe6, 0xb2, 0xdf, 0x75, 0x81,
        0xc6, 0xf3, 0x7f, 0x36, 0xd0, 0x22, 0xbc, 0x47, 0xc1, 0x3d, 0x13, 0x37,
        0x9a, 0x44, 0x96, 0xee, 0x6f, 0x07, 0xbb, 0xe1, 0x81, 0xf9, 0x27, 0x2e,
        0x2c, 0x53, 0xf5, 0x53, 0xc6, 0x12, 0x88, 0x0f, 0xeb, 0x8a, 0x2b, 0x43,
        0x08, 0xc0, 0x5b, 0x38, 0xed, 0x65, 0x8c, 0x28, 0x1b, 0xee, 0x19, 0x06,
        0x00, 0x43, 0x0b, 0x73, 0xd6, 0x16, 0x26, 0x89, 0x8b, 0x83, 0x60, 0x57,
        0xaf, 0x2c, 0x5b, 0xc5, 0x52, 0x51,
    };
    static const std::uint8_t concatenated_checksums[] = {
        0x28, 0xb5, 0x2f, 0xfd, 0x64, 0x28, 0x04, 0x55, 0x01, 0x00, 0x14, 0x02,
        0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x20, 0x7a, 0x73, 0x74, 0x64, 0x20, 0x66,
        0x69, 0x6e, 0x69, 0x74, 0x65, 0x20, 0x73, 0x74, 0x61, 0x74, 0x65, 0x20,
        0x65, 0x6e, 0x74, 0x72, 0x6f, 0x70, 0x79, 0x21, 0x0a, 0x01, 0x00, 0x21,
        0x88, 0xfc, 0xea, 0x09, 0x2d, 0x3c, 0xb5, 0xe6, 0x28, 0xb5, 0x2f, 0xfd,
        0x64, 0xf0, 0x04, 0x7d, 0x01, 0x00, 0x64, 0x02, 0x63, 0x6f, 0x6e, 0x63,
        0x61, 0x74, 0x20, 0x66, 0x72, 0x61, 0x6d, 0x65, 0x20, 0x63, 0x68, 0x65,
        0x63, 0x6b, 0x73, 0x75, 0x6d, 0x20, 0x74, 0x65, 0x73, 0x74, 0x20, 0x30,
        0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x0a, 0x01, 0x00,
        0x3e, 0x2e, 0xfd, 0xea, 0x09, 0x4c, 0x81, 0x3f, 0x9a,
    };

    const std::string phrase = "the quick brown fox jumps over the lazy dog. ";
    const std::vector<std::uint8_t> expected_predefined =
        repeat_text(phrase, 300U);
    const std::vector<std::uint8_t> expected_huffman_one =
        alphabet_bytes(96U);
    const std::vector<std::uint8_t> expected_huffman_four =
        alphabet_bytes(300U);
    std::vector<std::uint8_t> expected_concat =
        repeat_text("hello zstd finite state entropy!\n", 40U);
    const std::vector<std::uint8_t> second =
        repeat_text("concat frame checksum test 0123456789\n", 40U);
    expected_concat.insert(expected_concat.end(), second.begin(), second.end());

    struct Vector {
        const std::uint8_t* data;
        std::size_t size;
        const std::vector<std::uint8_t>* expected;
    };
    const Vector vectors[] = {
        {predefined_frame, sizeof(predefined_frame), &expected_predefined},
        {huffman_one_stream, sizeof(huffman_one_stream), &expected_huffman_one},
        {huffman_four_streams, sizeof(huffman_four_streams),
         &expected_huffman_four},
        {concatenated_checksums, sizeof(concatenated_checksums),
         &expected_concat},
    };
    for (const Vector& vector : vectors) {
        std::vector<std::uint8_t> output;
        zstd_lite::Error error;
        CHECK(zstd_lite::decompress(vector.data, vector.size, output,
                                    zstd_lite::DecompressOptions(), &error));
        CHECK(output.size() == vector.expected->size());
        CHECK(std::memcmp(output.data(), vector.expected->data(),
                          output.size()) == 0);
    }
}

void test_malformed_frames() {
    const std::string phrase = "the quick brown fox jumps over the lazy dog. ";
    const std::vector<std::uint8_t> source = repeat_text(phrase, 300U);
    zstd_lite::CompressOptions options;
    options.checksum = false;
    std::vector<std::uint8_t> compressed;
    zstd_lite::Error error;
    CHECK(zstd_lite::compress(source.data(), source.size(), compressed,
                              options, &error));

    auto expect_failure = [](const std::vector<std::uint8_t>& frame) {
        std::vector<std::uint8_t> output;
        zstd_lite::Error failure;
        CHECK(!zstd_lite::decompress(frame.data(), frame.size(), output,
                                     zstd_lite::DecompressOptions(),
                                     &failure));
    };

    std::vector<std::uint8_t> bad = compressed;
    bad[0] = 0x00U;
    expect_failure(bad);

    bad = compressed;
    bad[4] = static_cast<std::uint8_t>(bad[4] | 0x08U);
    expect_failure(bad);

    bad = compressed;
    bad.resize(3U);
    expect_failure(bad);

    bad = compressed;
    bad.resize(bad.size() - 1U);
    expect_failure(bad);

    bad = compressed;
    const std::size_t header_offset = first_block_header_offset(bad);
    CHECK(header_offset + 2U < bad.size());
    bad[header_offset] =
        static_cast<std::uint8_t>(bad[header_offset] | 0x06U);
    expect_failure(bad);

    std::vector<std::uint8_t> with_checksum;
    options.checksum = true;
    CHECK(zstd_lite::compress(source.data(), source.size(), with_checksum,
                              options, &error));
    const std::uint32_t checksum =
        static_cast<std::uint32_t>(
            zstd_lite::xxhash64(source.data(), source.size()) & 0xFFFFFFFFULL);
    CHECK(read_le32(with_checksum.data() + with_checksum.size() - 4U) ==
          checksum);
    bad = with_checksum;
    bad.back() = static_cast<std::uint8_t>(bad.back() ^ 0xFFU);
    expect_failure(bad);

    std::vector<std::uint8_t> output;
    zstd_lite::DecompressOptions limited;
    limited.max_output_size = 100U;
    CHECK(!zstd_lite::decompress(compressed.data(), compressed.size(), output,
                                 limited, &error));
}

void test_corrupt_probability_sum_frame() {
    std::vector<std::int16_t> norm = {16, 16};
    zstd_lite::bits::ForwardBitWriter writer;
    zstd_lite::Error error;
    CHECK(zstd_lite::fse::write_normalized_counts(norm, 1, 5, writer, &error));
    const std::vector<std::uint8_t> table_bytes = writer.take();
    const std::uint8_t truncated[] = {table_bytes[0]};
    std::size_t offset = 0;
    std::vector<std::int16_t> parsed;
    unsigned parsed_log = 0;
    zstd_lite::fse::Table table;
    CHECK(!zstd_lite::fse::read_normalized_counts(
        truncated, 1, offset, 1, 9, 5, parsed, parsed_log, &table, &error));
}

}  // namespace

int main() {
    test_xxhash64();
    test_bitstreams();
    test_fse_normalization();
    test_ncount_roundtrip();
    test_fse_state_roundtrip();
    test_sequence_codes();
    test_repeat_offsets();
    test_crafted_ll0_repeat();
    test_crafted_bad_offset();
    test_crafted_bad_fse_log();
    test_frame_roundtrips();
    test_large_window_path();
    test_interop_vectors();
    test_malformed_frames();
    test_corrupt_probability_sum_frame();

    std::printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
