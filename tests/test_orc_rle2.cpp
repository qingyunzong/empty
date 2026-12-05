#include "orc_rle2/orc_rle2.hpp"

#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <optional>
#include <vector>

using namespace orc_rle2;

namespace {

int g_checks = 0;
int g_failures = 0;

void report_failure(const char* expression, const char* file, int line) {
    ++g_failures;
    std::cerr << "FAIL " << file << ':' << line << " in " << expression
              << '\n';
}

#define CHECK(condition)                                                       \
    do {                                                                       \
        ++g_checks;                                                           \
        if (!(condition)) {                                                   \
            report_failure(#condition, __FILE__, __LINE__);                    \
        }                                                                      \
    } while (0)

#define CHECK_EQ(actual, expected)                                             \
    do {                                                                       \
        ++g_checks;                                                           \
        if (!((actual) == (expected))) {                                      \
            ++g_failures;                                                     \
            std::cerr << "FAIL " << __FILE__ << ':' << __LINE__               \
                      << " CHECK_EQ(" #actual ", " #expected ")\n";            \
        }                                                                      \
    } while (0)

template <typename Function>
bool throws_codec_error(Function function) {
    try {
        function();
    } catch (const CodecError&) {
        return true;
    } catch (...) {
        return false;
    }
    return false;
}

template <typename T>
std::vector<T> vector_of(std::initializer_list<T> values) {
    return std::vector<T>(values);
}

std::vector<std::int64_t> decode_signed_run(const std::vector<std::uint8_t>& bytes) {
    return decode_rle_v2_signed(bytes);
}

void test_width_mapping() {
    std::cout << "width mapping\n";
    const std::vector<std::uint8_t> expected = {
        1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
        17, 18, 19, 20, 21, 22, 23, 24, 26, 28, 30, 32, 40, 48, 56, 64};

    const auto& table = width_table();
    CHECK_EQ(table.size(), expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        CHECK_EQ(static_cast<std::uint32_t>(table[index]),
                 static_cast<std::uint32_t>(expected[index]));
        CHECK_EQ(width_bits_for_code(static_cast<std::uint8_t>(index)),
                 expected[index]);
    }

    CHECK_EQ(width_bits_for_code(0, true), 0U);
    CHECK_EQ(width_bits_for_code(0), 1U);
    CHECK_EQ(width_bits_for_code(3), 4U);
    CHECK_EQ(width_bits_for_code(15), 16U);
    CHECK_EQ(width_bits_for_code(23), 24U);
    CHECK_EQ(width_bits_for_code(24), 26U);
    CHECK_EQ(width_bits_for_code(27), 32U);
    CHECK_EQ(width_bits_for_code(31), 64U);

    CHECK_EQ(width_code_for_bits(1), 0U);
    CHECK_EQ(width_code_for_bits(3, WidthPolicy::Compact), 2U);
    CHECK_EQ(width_code_for_bits(3, WidthPolicy::Aligned), 3U);
    CHECK_EQ(width_code_for_bits(5, WidthPolicy::Compact), 4U);
    CHECK_EQ(width_code_for_bits(5, WidthPolicy::Aligned), 7U);
    CHECK_EQ(width_code_for_bits(25), 24U);
    CHECK_EQ(width_code_for_bits(64), 31U);
    CHECK_EQ(closest_fixed_bits(25), 26U);
    CHECK_EQ(closest_fixed_bits(31), 32U);
    CHECK_EQ(aligned_fixed_bits(3), 4U);
    CHECK_EQ(aligned_fixed_bits(5), 8U);
    CHECK_EQ(aligned_fixed_bits(33), 40U);
    CHECK(throws_codec_error([] { width_bits_for_code(32); }));
}

void test_official_vectors() {
    std::cout << "official ORC vectors\n";

    const std::vector<std::uint8_t> short_repeat =
        encode_short_repeat_unsigned(10000, 5);
    const std::vector<std::uint8_t> expected_short_repeat = {
        0x0A, 0x27, 0x10};
    CHECK_EQ(short_repeat, expected_short_repeat);
    const DecodedRun short_run = decode_next_run(short_repeat);
    CHECK_EQ(short_run.mode, Mode::ShortRepeat);
    CHECK_EQ(short_run.count, 5U);
    CHECK_EQ(short_run.consumed_bytes, 3U);
    CHECK_EQ(short_run.values,
             vector_of<std::uint64_t>({10000, 10000, 10000, 10000, 10000}));

    const std::vector<std::uint64_t> direct_values = {
        23713, 43806, 57005, 48879};
    const std::vector<std::uint8_t> direct = encode_direct_unsigned(direct_values);
    const std::vector<std::uint8_t> expected_direct = {
        0x5E, 0x03, 0x5C, 0xA1, 0xAB, 0x1E, 0xDE, 0xAD, 0xBE, 0xEF};
    CHECK_EQ(direct, expected_direct);
    const DecodedRun direct_run = decode_next_run(direct);
    CHECK_EQ(direct_run.mode, Mode::Direct);
    CHECK_EQ(direct_run.values, direct_values);
    CHECK_EQ(direct_run.consumed_bytes, direct.size());

    const std::vector<std::uint64_t> delta_values = {
        2, 3, 5, 7, 11, 13, 17, 19, 23, 29};
    const std::vector<std::uint8_t> delta = encode_delta_unsigned(delta_values);
    const std::vector<std::uint8_t> expected_delta = {
        0xC6, 0x09, 0x02, 0x02, 0x22, 0x42, 0x42, 0x46};
    CHECK_EQ(delta, expected_delta);
    const DecodedRun delta_run = decode_next_run(delta);
    CHECK_EQ(delta_run.mode, Mode::Delta);
    CHECK_EQ(delta_run.values, delta_values);
    CHECK_EQ(delta_run.consumed_bytes, delta.size());

    const std::vector<std::uint8_t> byte_run =
        encode_byte_rle1(std::vector<std::uint8_t>{
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    CHECK_EQ(byte_run.front(), 13U);
    CHECK_EQ(decode_byte_rle1(byte_run).size(), 16U);

    const std::vector<std::uint8_t> literal =
        encode_byte_rle1(std::vector<std::uint8_t>{0x44, 0x45});
    const std::vector<std::uint8_t> expected_literal = {0xFE, 0x44, 0x45};
    CHECK_EQ(literal, expected_literal);
    CHECK_EQ(decode_byte_rle1(literal),
             vector_of<std::uint8_t>({0x44, 0x45}));

    const std::vector<std::uint8_t> hundred_zero_present(100, 0);
    CHECK_EQ(encode_present_stream(hundred_zero_present),
             vector_of<std::uint8_t>({0x61, 0x00}));
}

void test_short_repeat_extremes() {
    std::cout << "SHORT_REPEAT extremes\n";
    const std::vector<std::int64_t> values = {
        std::numeric_limits<std::int64_t>::min(),
        std::numeric_limits<std::int64_t>::max(),
        -1,
        0,
        1};

    for (const std::int64_t value : values) {
        const std::vector<std::uint8_t> bytes =
            encode_short_repeat_signed(value, 3);
        const std::vector<std::int64_t> decoded = decode_signed_run(bytes);
        CHECK_EQ(decoded, vector_of<std::int64_t>({value, value, value}));
        CHECK_EQ(decode_next_run(bytes, 0, Signedness::Signed).mode,
                 Mode::ShortRepeat);
    }

    const std::vector<std::uint8_t> min_bytes =
        encode_short_repeat_signed(std::numeric_limits<std::int64_t>::min(), 3);
    const std::vector<std::uint8_t> expected_min = {
        0x38, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    CHECK_EQ(min_bytes, expected_min);

    const std::vector<std::uint8_t> max_bytes =
        encode_short_repeat_signed(std::numeric_limits<std::int64_t>::max(), 3);
    const std::vector<std::uint8_t> expected_max = {
        0x38, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFE};
    CHECK_EQ(max_bytes, expected_max);

    CHECK(throws_codec_error([] { encode_short_repeat_unsigned(1, 2); }));
    CHECK(throws_codec_error([] { encode_short_repeat_unsigned(1, 11); }));
}

void test_direct_zigzag_and_full_width() {
    std::cout << "DIRECT ZigZag and 64-bit values\n";

    const std::vector<std::uint8_t> minus_one =
        encode_direct_signed(std::vector<std::int64_t>{-1});
    CHECK_EQ(minus_one, vector_of<std::uint8_t>({0x40, 0x00, 0x80}));
    CHECK_EQ(decode_rle_v2_signed(minus_one),
             std::vector<std::int64_t>{-1});

    const std::vector<std::uint8_t> one =
        encode_direct_signed(std::vector<std::int64_t>{1});
    CHECK_EQ(one, vector_of<std::uint8_t>({0x42, 0x00, 0x80}));
    CHECK_EQ(decode_rle_v2_signed(one), std::vector<std::int64_t>{1});

    const std::vector<std::int64_t> signed_values = {
        0,
        -1,
        1,
        -2,
        2,
        -1234567890123LL,
        std::numeric_limits<std::int64_t>::min(),
        std::numeric_limits<std::int64_t>::max()};
    const std::vector<std::uint8_t> signed_bytes =
        encode_direct_signed(signed_values);
    const DecodedRun signed_run =
        decode_next_run(signed_bytes, 0, Signedness::Signed);
    CHECK_EQ(signed_run.mode, Mode::Direct);
    CHECK_EQ(decode_rle_v2_signed(signed_bytes), signed_values);

    const std::vector<std::uint64_t> unsigned_values = {
        0,
        1,
        2,
        0x7FFFFFFFFFFFFFFFULL,
        0x8000000000000000ULL,
        std::numeric_limits<std::uint64_t>::max() - 1,
        std::numeric_limits<std::uint64_t>::max(),
        1234567890123456789ULL};
    const std::vector<std::uint8_t> unsigned_bytes =
        encode_direct_unsigned(unsigned_values);
    CHECK_EQ(decode_rle_v2_unsigned(unsigned_bytes), unsigned_values);
    CHECK_EQ(decode_next_run(unsigned_bytes).count,
             static_cast<std::uint32_t>(unsigned_values.size()));

    const std::vector<std::uint64_t> packed_three = {1, 2, 3};
    const std::vector<std::uint8_t> packed_bytes =
        encode_direct_packed(packed_three, 3);
    CHECK_EQ(decode_rle_v2_unsigned(packed_bytes), packed_three);
    CHECK(throws_codec_error(
        [&] { encode_direct_packed(std::vector<std::uint64_t>{8}, 3); }));
}

void test_patched_base() {
    std::cout << "PATCHED_BASE and >255 gap continuation\n";

    const std::vector<std::uint64_t> example = {
        2000, 2000, 2020, 2040, 1026010};
    PatchedBaseOptions options;
    options.low_width_bits = 8;
    const std::vector<std::uint8_t> bytes =
        encode_patched_base_unsigned(example, options);
    const DecodedRun run = decode_next_run(bytes);
    CHECK_EQ(run.mode, Mode::PatchedBase);
    CHECK_EQ(run.values, example);
    CHECK_EQ(run.consumed_bytes, bytes.size());
    CHECK_EQ(run.patches.size(), 1U);
    CHECK_EQ(run.patches[0].gap, 4U);
    CHECK_EQ(run.patches[0].patch, 4000ULL);
    CHECK_EQ(run.patches[0].packed_bits, 15U);

    const std::vector<std::int64_t> signed_example = {
        -2000, -2000, -1980, -1960, 1022010};
    const std::vector<std::uint8_t> signed_bytes =
        encode_patched_base_signed(signed_example, options);
    const DecodedRun signed_run =
        decode_next_run(signed_bytes, 0, Signedness::Signed);
    CHECK_EQ(signed_run.mode, Mode::PatchedBase);
    CHECK_EQ(decode_rle_v2_signed(signed_bytes), signed_example);
    CHECK_EQ(signed_run.patches.size(), 1U);
    CHECK_EQ(signed_run.patches[0].gap, 4U);
    CHECK_EQ(signed_run.patches[0].patch, 4000ULL);

    const std::uint32_t length = 301;
    std::vector<std::uint64_t> large_gap(length, 0);
    large_gap[300] = (4000ULL << 8) | 10ULL;
    const std::vector<std::uint8_t> large_bytes =
        encode_patched_base_unsigned(large_gap, options);
    const DecodedRun large_run = decode_next_run(large_bytes);
    CHECK_EQ(large_run.mode, Mode::PatchedBase);
    CHECK_EQ(large_run.values, large_gap);
    CHECK_EQ(large_run.patches.size(), 2U);
    CHECK_EQ(large_run.patches[0].gap, 255U);
    CHECK_EQ(large_run.patches[0].patch, 0ULL);
    CHECK_EQ(large_run.patches[1].gap, 44U);
    CHECK_EQ(large_run.patches[1].patch, 4000ULL);

    std::vector<std::uint64_t> boundary_gap(512, 0);
    boundary_gap[511] = (4000ULL << 8) | 10ULL;
    const std::vector<std::uint8_t> boundary_bytes =
        encode_patched_base_unsigned(boundary_gap, options);
    const DecodedRun boundary_run = decode_next_run(boundary_bytes);
    CHECK_EQ(boundary_run.values, boundary_gap);
    CHECK_EQ(boundary_run.patches.size(), 2U);
    CHECK_EQ(boundary_run.patches[0].gap, 255U);
    CHECK_EQ(boundary_run.patches[0].patch, 0ULL);
    CHECK_EQ(boundary_run.patches[1].gap, 255U);
    CHECK_EQ(boundary_run.patches[1].patch, 4000ULL);

    std::vector<std::uint64_t> variable_widths = {
        1, 2, 3, 4, 5, 6, 7, 8, 100, 1000, 100000, 1000000000ULL};
    const std::vector<std::uint8_t> auto_bytes =
        encode_patched_base_unsigned(variable_widths);
    CHECK_EQ(decode_rle_v2_unsigned(auto_bytes), variable_widths);

    const std::vector<std::int64_t> signed_byte_boundary = {
        -45000000000000000LL, -44000000000000000LL, 100};
    const std::vector<std::uint8_t> signed_boundary_bytes =
        encode_patched_base_signed(signed_byte_boundary);
    const DecodedRun signed_boundary_run =
        decode_next_run(signed_boundary_bytes, 0, Signedness::Signed);
    CHECK_EQ(signed_boundary_run.mode, Mode::PatchedBase);
    CHECK_EQ(decode_rle_v2_signed(signed_boundary_bytes),
             signed_byte_boundary);
}

void test_delta_variants() {
    std::cout << "DELTA monotonic and fixed-step variants\n";

    const std::vector<std::uint64_t> fixed_unsigned = {10, 20, 30, 40, 50};
    const std::vector<std::uint8_t> fixed_bytes =
        encode_delta_unsigned(fixed_unsigned);
    CHECK_EQ(fixed_bytes,
             vector_of<std::uint8_t>({0xC0, 0x04, 0x0A, 0x14}));
    const DecodedRun fixed_run = decode_next_run(fixed_bytes);
    CHECK_EQ(fixed_run.mode, Mode::Delta);
    CHECK_EQ(fixed_run.values, fixed_unsigned);

    const std::vector<std::int64_t> decreasing_signed = {
        10, 0, -10, -20, -30};
    const std::vector<std::uint8_t> decreasing_bytes =
        encode_delta_signed(decreasing_signed);
    CHECK_EQ(decreasing_bytes,
             vector_of<std::uint8_t>({0xC0, 0x04, 0x14, 0x13}));
    CHECK_EQ(decode_rle_v2_signed(decreasing_bytes), decreasing_signed);

    const std::vector<std::int64_t> varying_decreasing = {
        100, 97, 91, 79, 60, -100, -250};
    const std::vector<std::uint8_t> varying_bytes =
        encode_delta_signed(varying_decreasing);
    const DecodedRun varying_run =
        decode_next_run(varying_bytes, 0, Signedness::Signed);
    CHECK_EQ(varying_run.mode, Mode::Delta);
    CHECK_EQ(decode_rle_v2_signed(varying_bytes), varying_decreasing);

    std::vector<std::int64_t> long_step;
    for (std::int64_t value = -100; value <= 411; ++value) {
        long_step.push_back(value);
    }
    const std::vector<std::uint8_t> long_bytes =
        encode_delta_signed(long_step);
    CHECK_EQ(decode_rle_v2_signed(long_bytes), long_step);

    CHECK(throws_codec_error(
        [] { encode_delta_unsigned(std::vector<std::uint64_t>{1}); }));
    CHECK(throws_codec_error(
        [] { encode_delta_unsigned(std::vector<std::uint64_t>{1, 1}); }));
    CHECK(throws_codec_error(
        [] { encode_delta_unsigned(std::vector<std::uint64_t>{1, 3, 2}); }));
}

void test_present_streams() {
    std::cout << "PRESENT byte RLEv1 streams\n";

    std::vector<std::uint8_t> dense(300);
    for (std::size_t index = 0; index < dense.size(); ++index) {
        dense[index] = static_cast<std::uint8_t>((index % 3U) == 0 ? 0 : 1);
    }
    const std::vector<std::uint8_t> dense_encoded = encode_present_stream(dense);
    const std::vector<std::uint8_t> dense_decoded =
        decode_present_stream(dense_encoded);
    CHECK_EQ(dense_decoded, dense);
    CHECK_EQ(decode_present_bits(dense_encoded).size(), dense.size());

    std::vector<std::uint8_t> sparse(500, 1);
    const std::uint32_t null_positions[] = {0, 1, 2, 17, 127, 128, 255, 256, 499};
    for (const std::uint32_t position : null_positions) {
        sparse[position] = 0;
    }
    const std::vector<std::uint8_t> sparse_encoded =
        encode_present_stream(sparse);
    CHECK_EQ(decode_present_stream(sparse_encoded), sparse);
    CHECK(sparse_encoded.size() < sparse.size());

    std::vector<std::uint8_t> mixed(257);
    for (std::size_t index = 0; index < mixed.size(); ++index) {
        mixed[index] = static_cast<std::uint8_t>(index % 7U == 0 ||
                                                  index % 13U == 0 ? 0 : 1);
    }
    mixed[100] = 0;
    mixed[101] = 0;
    mixed[102] = 0;
    const std::vector<std::uint8_t> mixed_encoded = encode_present_stream(mixed);
    CHECK_EQ(decode_present_stream(mixed_encoded), mixed);

    CHECK(throws_codec_error([] {
        encode_present_stream(std::vector<std::uint8_t>{0, 2});
    }));
    CHECK(throws_codec_error([] {
        decode_byte_rle1(std::vector<std::uint8_t>{0x7F});
    }));
}

void test_nullable_coordination() {
    std::cout << "PRESENT + RLEv2 nullable coordination\n";

    std::vector<std::optional<std::int64_t>> column(400);
    const std::uint32_t null_positions[] = {
        0, 3, 127, 128, 255, 256, 300, 399};
    for (std::size_t index = 0; index < column.size(); ++index) {
        column[index] = static_cast<std::int64_t>(index * 7U) - 100000LL;
    }
    for (const std::uint32_t position : null_positions) {
        column[position] = std::nullopt;
    }
    column[398] = std::numeric_limits<std::int64_t>::min();

    const NullableInt64Column encoded = encode_nullable_i64(column);
    const std::vector<std::optional<std::int64_t>> decoded =
        decode_nullable_i64(encoded.present, encoded.data);
    CHECK_EQ(decoded.size(), column.size());
    for (std::size_t index = 0; index < column.size(); ++index) {
        CHECK_EQ(decoded[index].has_value(), column[index].has_value());
        if (column[index].has_value()) {
            CHECK_EQ(*decoded[index], *column[index]);
        }
    }

    std::vector<std::int64_t> raw_values(120);
    std::vector<std::uint8_t> present(120, 1);
    for (std::size_t index = 0; index < raw_values.size(); ++index) {
        raw_values[index] = static_cast<std::int64_t>(index) * 1000LL;
    }
    const std::uint32_t ignored_nulls[] = {5, 6, 7, 40, 119};
    for (const std::uint32_t position : ignored_nulls) {
        present[position] = 0;
        raw_values[position] = -987654321LL;
    }
    const NullableInt64Column separate =
        encode_presented_i64(raw_values, present);
    const auto separate_decoded =
        decode_nullable_i64(separate.present, separate.data);
    for (std::size_t index = 0; index < present.size(); ++index) {
        CHECK_EQ(separate_decoded[index].has_value(), present[index] != 0);
        if (present[index] != 0) {
            CHECK_EQ(*separate_decoded[index], raw_values[index]);
        }
    }

    std::vector<std::optional<std::uint64_t>> unsigned_column(180);
    for (std::size_t index = 0; index < unsigned_column.size(); ++index) {
        unsigned_column[index] =
            static_cast<std::uint64_t>(index) * 123456789ULL;
    }
    unsigned_column[0] = std::nullopt;
    unsigned_column[90] = std::nullopt;
    unsigned_column[179] = std::nullopt;
    unsigned_column[10] = std::numeric_limits<std::uint64_t>::max();
    const NullableUInt64Column unsigned_encoded =
        encode_nullable_u64(unsigned_column);
    const auto unsigned_decoded =
        decode_nullable_u64(unsigned_encoded.present, unsigned_encoded.data);
    CHECK_EQ(unsigned_decoded, unsigned_column);

    const NullableInt64Column all_null =
        encode_nullable_i64(std::vector<std::optional<std::int64_t>>{
            std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    CHECK(all_null.data.empty());
    const auto all_null_decoded =
        decode_nullable_i64(all_null.present, all_null.data);
    CHECK_EQ(all_null_decoded.size(), 4U);
    for (const auto& value : all_null_decoded) {
        CHECK(!value.has_value());
    }
}

void test_adaptive_selector() {
    std::cout << "adaptive mode selection and multi-run streams\n";

    SelectorOptions options;
    StreamReport report;
    const std::vector<std::int64_t> repeated_small(7, 42);
    const std::vector<std::uint8_t> repeated_bytes =
        encode_stream_signed(repeated_small, options, &report);
    CHECK_EQ(report.modes.size(), 1U);
    CHECK_EQ(report.modes[0], Mode::ShortRepeat);
    CHECK_EQ(report.run_bytes.size(), 1U);
    CHECK_EQ(report.run_bytes[0], repeated_bytes.size());
    CHECK_EQ(decode_rle_v2_signed(repeated_bytes), repeated_small);

    std::vector<std::int64_t> arithmetic;
    for (std::int64_t value = -20; value <= 20; ++value) {
        arithmetic.push_back(value);
    }
    StreamReport delta_report;
    const std::vector<std::uint8_t> arithmetic_bytes =
        encode_stream_signed(arithmetic, options, &delta_report);
    CHECK(!delta_report.modes.empty());
    CHECK_EQ(delta_report.modes[0], Mode::Delta);
    CHECK_EQ(decode_rle_v2_signed(arithmetic_bytes), arithmetic);

    std::vector<std::uint64_t> pseudo_random;
    std::uint64_t state = 0x123456789ABCDEF0ULL;
    for (std::size_t index = 0; index < 1300; ++index) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        pseudo_random.push_back(state);
    }
    StreamReport random_report;
    const std::vector<std::uint8_t> random_bytes =
        encode_stream_unsigned(pseudo_random, options, &random_report);
    CHECK(!random_report.modes.empty());
    CHECK_EQ(decode_rle_v2_unsigned(random_bytes), pseudo_random);

    std::vector<std::int64_t> mixed;
    for (std::size_t index = 0; index < 1000; ++index) {
        if (index % 17 == 0) {
            mixed.push_back(1000000000LL + static_cast<std::int64_t>(index));
        } else if (index % 3 == 0) {
            mixed.push_back(-static_cast<std::int64_t>(index) * 1000LL);
        } else {
            mixed.push_back(static_cast<std::int64_t>(index % 97));
        }
    }
    const std::vector<std::uint8_t> mixed_bytes =
        encode_stream_signed(mixed, options);
    CHECK_EQ(decode_rle_v2_signed(mixed_bytes), mixed);

    const std::vector<std::uint8_t> empty_bytes =
        encode_stream_unsigned(std::vector<std::uint64_t>{});
    CHECK(empty_bytes.empty());
    CHECK(decode_rle_v2_unsigned(empty_bytes).empty());

    for (const std::size_t length : {1U, 2U, 3U, 10U, 11U, 511U, 512U,
                                     513U, 1024U, 1500U}) {
        std::vector<std::uint64_t> values(length);
        for (std::size_t index = 0; index < length; ++index) {
            values[index] = (static_cast<std::uint64_t>(index) *
                             0x9E3779B97F4A7C15ULL) ^
                            0xBF58476D1CE4E5B9ULL;
        }
        const std::vector<std::uint8_t> bytes =
            encode_stream_unsigned(values, options);
        CHECK_EQ(decode_rle_v2_unsigned(bytes), values);
    }
}

void test_stream_validation() {
    std::cout << "validation and truncation\n";

    CHECK(throws_codec_error([] {
        decode_next_run(std::vector<std::uint8_t>{0xFF}, 0,
                        Signedness::Unsigned);
    }));
    CHECK(throws_codec_error([] {
        decode_next_run(std::vector<std::uint8_t>{0x40}, 0,
                        Signedness::Unsigned);
    }));
    CHECK(throws_codec_error([] {
        decode_next_run(std::vector<std::uint8_t>{0x80, 0, 0, 0}, 0,
                        Signedness::Unsigned);
    }));

    SelectorOptions bad_block;
    bad_block.block_size = 0;
    CHECK(throws_codec_error([&] {
        encode_stream_unsigned(std::vector<std::uint64_t>{1}, bad_block);
    }));
}

}  // namespace

int main() {
    test_width_mapping();
    test_official_vectors();
    test_short_repeat_extremes();
    test_direct_zigzag_and_full_width();
    test_patched_base();
    test_delta_variants();
    test_present_streams();
    test_nullable_coordination();
    test_adaptive_selector();
    test_stream_validation();

    std::cout << g_checks << " checks, " << g_failures << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
