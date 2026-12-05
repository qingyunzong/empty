#include "cbor/cbor.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace {

using cbor::Value;

int g_check_count = 0;
int g_failure_count = 0;

void report_check(bool condition, const char* file, int line, const char* expression) {
    ++g_check_count;
    if (!condition) {
        ++g_failure_count;
        std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", file, line, expression);
    }
}

#define CHECK(condition) \
    ::report_check(static_cast<bool>(condition), __FILE__, __LINE__, #condition)

template <typename TestFunction>
void run_test(const char* name, TestFunction test_function) {
    try {
        test_function();
        std::printf("[PASS] %s\n", name);
    } catch (const std::exception& error) {
        ++g_failure_count;
        std::fprintf(stderr, "[FAIL] %s: %s\n", name, error.what());
    }
}

template <typename Action>
bool throws_error_code(Action action, cbor::ErrorCode expected) {
    try {
        action();
    } catch (const cbor::CborError& error) {
        return error.code() == expected;
    } catch (...) {
        return false;
    }
    return false;
}

#define CHECK_ERROR_CODE(expression, error_code) \
    CHECK(::throws_error_code([&]() { expression; }, cbor::ErrorCode::error_code))

cbor::Bytes hex_bytes(std::string_view hex) {
    return cbor::hex_decode(hex);
}

cbor::Value decode_hex(std::string_view hex,
                       cbor::DecodeOptions options = cbor::DecodeOptions{}) {
    return cbor::decode(cbor::hex_decode(hex), options);
}

std::string encode_hex(const cbor::Value& value) {
    return cbor::hex_encode(cbor::encode(value));
}

void check_hex_roundtrip(const char* hex) {
    cbor::Bytes bytes = cbor::hex_decode(hex);
    cbor::Value value = cbor::decode(bytes);
    CHECK(cbor::hex_encode(cbor::encode(value)) == hex);
}

void expect_deterministic_rejection(const char* hex, cbor::ErrorCode expected) {
    cbor::Bytes bytes = cbor::hex_decode(hex);
    try {
        cbor::decode_deterministic(bytes);
        ++g_failure_count;
        std::fprintf(stderr,
                     "rejection vector %s: expected error %d but decoding succeeded\n",
                     hex, static_cast<int>(expected));
    } catch (const cbor::CborError& error) {
        if (error.code() != expected) {
            ++g_failure_count;
            std::fprintf(stderr,
                         "rejection vector %s: expected error %d but got %d (%s)\n",
                         hex, static_cast<int>(expected),
                         static_cast<int>(error.code()), error.what());
        }
    } catch (const std::exception& error) {
        ++g_failure_count;
        std::fprintf(stderr, "rejection vector %s: unexpected exception: %s\n",
                     hex, error.what());
    }
    CHECK(!cbor::is_deterministic(bytes));
}

void test_rfc8949_appendix_a_integers() {
    struct UnsignedCase {
        const char* hex;
        std::uint64_t expected;
    };
    const UnsignedCase unsigned_cases[] = {
        {"00", 0ULL},
        {"01", 1ULL},
        {"0a", 10ULL},
        {"17", 23ULL},
        {"1818", 24ULL},
        {"1819", 25ULL},
        {"1864", 100ULL},
        {"18ff", 255ULL},
        {"1903e8", 1000ULL},
        {"190100", 256ULL},
        {"19ffff", 65535ULL},
        {"1a000f4240", 1'000'000ULL},
        {"1a00010000", 65536ULL},
        {"1affffffff", static_cast<std::uint64_t>(
                            std::numeric_limits<std::uint32_t>::max())},
        {"1b000000e8d4a51000", 1'000'000'000'000ULL},
        {"1b0000000100000000", 4'294'967'296ULL},
        {"1b7fffffffffffffff",
         static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())},
        {"1b8000000000000000", 1ULL << 63},
        {"1bffffffffffffffff", std::numeric_limits<std::uint64_t>::max()},
    };

    for (const UnsignedCase& test_case : unsigned_cases) {
        cbor::Value value = decode_hex(test_case.hex);
        CHECK(value.is_unsigned());
        CHECK(value.unsigned_integer() == test_case.expected);
        CHECK(encode_hex(value) == test_case.hex);
    }

    struct NegativeCase {
        const char* hex;
        std::uint64_t argument;
    };
    const NegativeCase negative_cases[] = {
        {"20", 0ULL},
        {"21", 1ULL},
        {"37", 23ULL},
        {"3818", 24ULL},
        {"3819", 25ULL},
        {"38ff", 255ULL},
        {"3903e7", 999ULL},
        {"390100", 256ULL},
        {"39ffff", 65535ULL},
        {"3a000f423f", 999'999ULL},
        {"3a00010000", 65536ULL},
        {"3affffffff", static_cast<std::uint64_t>(
                            std::numeric_limits<std::uint32_t>::max())},
        {"3b000000e8d4a50fff", 999'999'999'999ULL},
        {"3b0000000100000000", 4'294'967'296ULL},
        {"3b7ffffffffffffffe",
         static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - 1U},
        {"3b7fffffffffffffff",
         static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())},
        {"3b8000000000000000", 1ULL << 63},
        {"3bfffffffffffffffe", std::numeric_limits<std::uint64_t>::max() - 1U},
        {"3bffffffffffffffff", std::numeric_limits<std::uint64_t>::max()},
    };

    for (const NegativeCase& test_case : negative_cases) {
        cbor::Value value = decode_hex(test_case.hex);
        CHECK(value.is_negative());
        CHECK(value.negative_argument() == test_case.argument);
        CHECK(encode_hex(value) == test_case.hex);
    }

    CHECK(decode_hex("20").signed_integer().value() == -1);
    CHECK(decode_hex("37").signed_integer().value() == -24);
    CHECK(decode_hex("3b7fffffffffffffff").signed_integer().value() ==
          std::numeric_limits<std::int64_t>::min());
    CHECK(!decode_hex("3b8000000000000000").signed_integer().has_value());
    CHECK(!decode_hex("3bffffffffffffffff").signed_integer().has_value());

    cbor::Value boundary = cbor::Value::negative_integer(
        std::numeric_limits<std::uint64_t>::max());
    CHECK(boundary.negative_argument() == std::numeric_limits<std::uint64_t>::max());
    CHECK(encode_hex(boundary) == "3bffffffffffffffff");
    CHECK(cbor::decode_deterministic(hex_bytes("3bffffffffffffffff")).is_negative());
}

void test_rfc8949_appendix_a_strings_containers_tags_floats() {
    CHECK(decode_hex("40").bytes().empty());
    const cbor::Bytes expected_four_bytes{1, 2, 3, 4};
    CHECK(decode_hex("4401020304").bytes() == expected_four_bytes);
    CHECK(decode_hex("60").text().empty());
    CHECK(decode_hex("6161").text() == "a");
    CHECK(decode_hex("6449455446").text() == "IETF");
    CHECK(decode_hex("62c3bc").text() == "\xc3\xbc");
    CHECK(decode_hex("63e282ac").text() == "\xe2\x82\xac");

    cbor::Value array = decode_hex("83010203");
    CHECK(array.is_array());
    CHECK(array.array().size() == 3);
    CHECK(array.array()[0].unsigned_integer() == 1);
    CHECK(array.array()[1].unsigned_integer() == 2);
    CHECK(array.array()[2].unsigned_integer() == 3);
    CHECK(encode_hex(array) == "83010203");

    cbor::Value nested = decode_hex("8201820203");
    CHECK(nested.array().size() == 2);
    CHECK(nested.array()[0].unsigned_integer() == 1);
    CHECK(nested.array()[1].array()[0].unsigned_integer() == 2);
    CHECK(nested.array()[1].array()[1].unsigned_integer() == 3);

    cbor::Value map = decode_hex("a2616101616202");
    CHECK(map.is_map());
    CHECK(map.map().size() == 2);
    CHECK(map.map()[0].key.text() == "a");
    CHECK(map.map()[0].value.unsigned_integer() == 1);
    CHECK(map.map()[1].key.text() == "b");
    CHECK(map.map()[1].value.unsigned_integer() == 2);
    CHECK(encode_hex(map) == "a2616101616202");

    cbor::Value singleton_map = decode_hex("a10001");
    CHECK(singleton_map.map().size() == 1);
    CHECK(singleton_map.map()[0].key.unsigned_integer() == 0);
    CHECK(singleton_map.map()[0].value.unsigned_integer() == 1);
    CHECK(encode_hex(singleton_map) == "a10001");

    cbor::Value integer_map = decode_hex("a201020304");
    CHECK(integer_map.map()[0].key.unsigned_integer() == 1);
    CHECK(integer_map.map()[0].value.unsigned_integer() == 2);
    CHECK(integer_map.map()[1].key.unsigned_integer() == 3);
    CHECK(integer_map.map()[1].value.unsigned_integer() == 4);
    CHECK(encode_hex(integer_map) == "a201020304");

    cbor::Value tag_zero = cbor::Value::tag(
        0, cbor::Value::text("2013-03-11T17:09:00Z"));
    const std::string tag_zero_hex = encode_hex(tag_zero);
    CHECK(tag_zero_hex ==
          "c074323031332d30332d31315431373a30393a30305a");
    cbor::Value decoded_tag_zero = decode_hex(tag_zero_hex);
    CHECK(decoded_tag_zero.tag().number == 0);
    CHECK(decoded_tag_zero.tag().content.text() == "2013-03-11T17:09:00Z");
    CHECK(cbor::is_deterministic(hex_bytes(tag_zero_hex)));

    cbor::Value tag_one = decode_hex("c11a513e0fac");
    CHECK(tag_one.tag().number == 1);
    CHECK(tag_one.tag().content.unsigned_integer() == 1'363'021'740ULL);
    CHECK(encode_hex(tag_one) == "c11a513e0fac");

    const cbor::Bytes big_positive_payload = {
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    cbor::Value positive_bignum =
        cbor::Value::tag(2, cbor::Value::bytes(big_positive_payload));
    CHECK(encode_hex(positive_bignum) ==
          "c249010000000000000000");
    cbor::Value decoded_positive_bignum = decode_hex("c249010000000000000000");
    CHECK(decoded_positive_bignum.tag().number == 2);
    CHECK(decoded_positive_bignum.tag().content.bytes() == big_positive_payload);

    cbor::Value negative_bignum =
        cbor::Value::tag(3, cbor::Value::bytes(big_positive_payload));
    CHECK(encode_hex(negative_bignum) ==
          "c349010000000000000000");
    cbor::Value decoded_negative_bignum = decode_hex("c349010000000000000000");
    CHECK(decoded_negative_bignum.tag().number == 3);
    CHECK(decoded_negative_bignum.tag().content.bytes() == big_positive_payload);

    CHECK(decode_hex("f4").boolean() == false);
    CHECK(decode_hex("f5").boolean() == true);
    CHECK(decode_hex("f6").is_null());
    CHECK(decode_hex("f7").is_undefined());

    check_hex_roundtrip("f90000");
    check_hex_roundtrip("f98000");
    check_hex_roundtrip("f93c00");
    check_hex_roundtrip("f93e00");
    check_hex_roundtrip("f97bff");
    check_hex_roundtrip("f97c00");
    check_hex_roundtrip("f9fc00");
    check_hex_roundtrip("f97e00");
    check_hex_roundtrip("fa47c35000");
    check_hex_roundtrip("fa7f7fffff");

    CHECK(decode_hex("f90001").floating().value == std::ldexp(1.0, -24));
    CHECK(std::isnan(decode_hex("f97e00").floating().value));
    CHECK(decode_hex("f97c00").floating().value ==
          std::numeric_limits<double>::infinity());
    CHECK(decode_hex("f9fc00").floating().value ==
          -std::numeric_limits<double>::infinity());
    CHECK(std::signbit(decode_hex("f98000").floating().value));
    CHECK(decode_hex("fa47c35000").floating().precision == 32);
    CHECK(decode_hex("fa47c35000").floating().value == 100'000.0);
    CHECK(decode_hex("fb7ff0000000000000").floating().precision == 64);
    CHECK(decode_hex("fb7ff0000000000000").floating().value ==
          std::numeric_limits<double>::infinity());
    CHECK(std::isnan(decode_hex("fb7ff8000000000000").floating().value));
}

void test_float16_bit_boundaries() {
    CHECK(cbor::half_to_double(0x0000) == 0.0);
    CHECK(std::signbit(cbor::half_to_double(0x8000)));
    CHECK(cbor::half_to_double(0x0001) == std::ldexp(1.0, -24));
    CHECK(cbor::half_to_double(0x03FF) == 1023.0 * std::ldexp(1.0, -24));
    CHECK(cbor::half_to_double(0x0400) == std::ldexp(1.0, -14));
    CHECK(cbor::half_to_double(0x3C00) == 1.0);
    CHECK(cbor::half_to_double(0x3E00) == 1.5);
    CHECK(cbor::half_to_double(0x4000) == 2.0);
    CHECK(cbor::half_to_double(0x7BFF) == 65504.0);
    CHECK(cbor::half_to_double(0xFBFF) == -65504.0);
    CHECK(cbor::half_to_double(0x7C00) ==
          std::numeric_limits<double>::infinity());
    CHECK(cbor::half_to_double(0xFC00) ==
          -std::numeric_limits<double>::infinity());
    CHECK(std::isnan(cbor::half_to_double(0x7E00)));
    CHECK(std::isnan(cbor::half_to_double(0x7E01)));
    CHECK(cbor::half_to_double(0x8001) == -std::ldexp(1.0, -24));

    for (std::uint32_t pattern = 0; pattern <= 0xFFFFU; ++pattern) {
        const std::uint16_t bits = static_cast<std::uint16_t>(pattern);
        const std::uint32_t exponent = (bits >> 10) & 0x1FU;
        if (exponent == 0x1FU && (bits & 0x03FFU) != 0) {
            CHECK(std::isnan(cbor::half_to_double(bits)));
            continue;
        }
        const double value = cbor::half_to_double(bits);
        CHECK(cbor::double_to_half_bits(value) == bits);
    }

    CHECK(cbor::float_to_half_bits(0.0F) == 0x0000U);
    CHECK(cbor::float_to_half_bits(-0.0F) == 0x8000U);
    CHECK(cbor::float_to_half_bits(1.0F) == 0x3C00U);
    CHECK(cbor::float_to_half_bits(1.5F) == 0x3E00U);
    CHECK(cbor::float_to_half_bits(65504.0F) == 0x7BFFU);
    CHECK(cbor::float_to_half_bits(std::numeric_limits<float>::infinity()) ==
          0x7C00U);
    CHECK(cbor::float_to_half_bits(-std::numeric_limits<float>::infinity()) ==
          0xFC00U);
    CHECK(cbor::double_to_half_bits(std::ldexp(1.0, -25)) == 0x0000U);
    CHECK(cbor::double_to_half_bits(std::ldexp(1.0, -24)) == 0x0001U);
    CHECK(cbor::double_to_half_bits(1.0 + std::ldexp(1.0, -11)) == 0x3C00U);
    CHECK(cbor::double_to_half_bits(1.0 + 1.5 * std::ldexp(1.0, -10)) ==
          0x3C02U);
    CHECK(cbor::double_to_half_bits(65520.0) == 0x7C00U);
    CHECK(cbor::double_to_half_bits(std::numeric_limits<double>::quiet_NaN()) ==
          0x7E00U);
}

void test_deterministic_encoding() {
    CHECK(encode_hex(cbor::Value::unsigned_integer(24)) == "1818");
    CHECK(encode_hex(cbor::Value::unsigned_integer(256)) == "190100");
    CHECK(encode_hex(cbor::Value::unsigned_integer(65536)) == "1a00010000");
    CHECK(encode_hex(cbor::Value::unsigned_integer(4'294'967'296ULL)) ==
          "1b0000000100000000");
    CHECK(encode_hex(cbor::Value::negative_integer(
              std::numeric_limits<std::uint64_t>::max())) ==
          "3bffffffffffffffff");

    cbor::Map unsorted = {
        {cbor::Value::text("a"), cbor::Value::unsigned_integer(30)},
        {cbor::Value::boolean(true), cbor::Value::null()},
        {cbor::Value::bytes(cbor::Bytes{0x00}),
         cbor::Value::unsigned_integer(20)},
        {cbor::Value::unsigned_integer(1),
         cbor::Value::unsigned_integer(10)},
    };
    cbor::Value sorted_map = cbor::Value::map(std::move(unsorted));
    const std::string expected_map_hex =
        "a4010a4100146161181ef5f6";
    CHECK(encode_hex(sorted_map) == expected_map_hex);
    CHECK(cbor::is_deterministic(hex_bytes(expected_map_hex)));

    CHECK(encode_hex(cbor::Value::float64(1.0)) == "f93c00");
    CHECK(encode_hex(cbor::Value::float64(1.5)) == "f93e00");
    CHECK(encode_hex(cbor::Value::float64(-0.0)) == "f98000");
    CHECK(encode_hex(cbor::Value::float64(
              std::numeric_limits<double>::infinity())) == "f97c00");
    CHECK(encode_hex(cbor::Value::float64(100'000.0)) == "fa47c35000");
    CHECK(encode_hex(cbor::Value::float64(16'777'216.0)) == "fa4b800000");
    CHECK(encode_hex(cbor::Value::float64(0.1)) ==
          "fb3fb999999999999a");
    CHECK(encode_hex(cbor::Value::float32(100'000.0F)) == "fa47c35000");
    CHECK(encode_hex(cbor::Value::float16(1.5)) == "f93e00");
    CHECK(encode_hex(cbor::Value::float64(
              std::numeric_limits<double>::quiet_NaN())) == "f97e00");

    cbor::Map duplicate = {
        {cbor::Value::unsigned_integer(1), cbor::Value::unsigned_integer(1)},
        {cbor::Value::unsigned_integer(1), cbor::Value::unsigned_integer(2)},
    };
    CHECK_ERROR_CODE(cbor::encode(cbor::Value::map(std::move(duplicate))),
                    DuplicateKey);

    cbor::Map distinct_types = {
        {cbor::Value::unsigned_integer(0), cbor::Value::unsigned_integer(1)},
        {cbor::Value::float64(0.0), cbor::Value::unsigned_integer(2)},
    };
    const std::string distinct_hex =
        encode_hex(cbor::Value::map(std::move(distinct_types)));
    CHECK(distinct_hex == "a20001f9000002");
    CHECK(cbor::is_deterministic(hex_bytes(distinct_hex)));
}

void test_deterministic_rejection() {
    expect_deterministic_rejection("1800", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("1817", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("f800", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("1900ff", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("1a000000ff", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("1b0000000000000018",
                                  cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("3800", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("5800", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("7800", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("9800", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("b800", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("5f4100ff", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("7f6161ff", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("9f0102ff", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("bf0102ff", cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("a202010102", cbor::ErrorCode::MapOrder);
    expect_deterministic_rejection("a201000101",
                                  cbor::ErrorCode::DuplicateKey);
    expect_deterministic_rejection("fb3ff0000000000000",
                                  cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("fa3f800000",
                                  cbor::ErrorCode::NonCanonical);
    expect_deterministic_rejection("0102", cbor::ErrorCode::TrailingData);
    expect_deterministic_rejection("1c", cbor::ErrorCode::ReservedAdditionalInfo);

    cbor::DecodeOptions standard_options;
    CHECK(decode_hex("1800", standard_options).unsigned_integer() == 0);
    cbor::DecodeOptions strict_options;
    strict_options.strict_deterministic = true;
    CHECK_ERROR_CODE(decode_hex("1800", strict_options), NonCanonical);
    CHECK_ERROR_CODE(decode_hex("ff"), UnexpectedBreak);
}

Value stream_with_split(const char* hex, std::size_t chunk_size) {
    cbor::Bytes full = cbor::hex_decode(hex);
    cbor::StreamDecoder decoder;
    Value result;
    bool received = false;

    for (std::size_t offset = 0; offset < full.size();) {
        const std::size_t size = std::min(chunk_size, full.size() - offset);
        decoder.feed(full.data() + offset, size);
        Value current;
        if (decoder.try_decode(current)) {
            CHECK(!received);
            received = true;
            result = std::move(current);
        }
        offset += size;
    }

    CHECK(received);
    decoder.finish();
    return result;
}

void check_nested_stream_value(const cbor::Value& root) {
    CHECK(root.is_array());
    CHECK(root.array().size() == 3);

    const cbor::Value& inner_indefinite = root.array()[0];
    CHECK(inner_indefinite.is_array());
    CHECK(inner_indefinite.array().size() == 2);
    CHECK(inner_indefinite.array()[0].unsigned_integer() == 1);
    CHECK(inner_indefinite.array()[1].unsigned_integer() == 2);

    const cbor::Value& definite_array = root.array()[1];
    CHECK(definite_array.is_array());
    CHECK(definite_array.array().size() == 2);
    CHECK(definite_array.array()[0].unsigned_integer() == 3);
    CHECK(definite_array.array()[1].unsigned_integer() == 4);

    const cbor::Map& map = root.array()[2].map();
    CHECK(map.size() == 1);
    CHECK(map[0].key.text() == "a");
    CHECK(map[0].value.unsigned_integer() == 1);
}

void test_streaming_indefinite_reassembly() {
    const char* indefinite_bytes_hex = "5f420102420304ff";
    const cbor::Bytes expected_four_bytes{1, 2, 3, 4};
    for (std::size_t chunk_size : {1U, 2U, 3U, 5U, 7U, 64U}) {
        Value value = stream_with_split(indefinite_bytes_hex, chunk_size);
        CHECK(value.is_bytes());
        CHECK(value.bytes() == expected_four_bytes);
    }

    const char* indefinite_text_hex = "7f626865626c6c616fff";
    for (std::size_t chunk_size : {1U, 2U, 4U, 8U, 64U}) {
        Value value = stream_with_split(indefinite_text_hex, chunk_size);
        CHECK(value.is_text());
        CHECK(value.text() == "hello");
    }

    const char* unicode_text_hex = "7f62c3a963e282acff";
    Value unicode_value = stream_with_split(unicode_text_hex, 1);
    CHECK(unicode_value.text() == "\xc3\xa9\xe2\x82\xac");

    const char* nested_hex = "9f9f0102ff820304bf616101ffff";
    Value parsed = decode_hex(nested_hex);
    check_nested_stream_value(parsed);

    for (std::size_t chunk_size : {1U, 2U, 3U, 4U, 7U, 16U}) {
        Value streamed = stream_with_split(nested_hex, chunk_size);
        check_nested_stream_value(streamed);
    }

    std::vector<cbor::Bytes> explicit_fragments = {
        cbor::hex_decode("9f9f"),
        cbor::hex_decode("0102ff82"),
        cbor::hex_decode("0304bf"),
        cbor::hex_decode("616101ff"),
        cbor::hex_decode("ff"),
    };
    Value fragmented = cbor::decode_fragments(explicit_fragments);
    check_nested_stream_value(fragmented);

    cbor::StreamDecoder decoder;
    Value value;
    decoder.feed(cbor::hex_decode("5f42"));
    CHECK(!decoder.try_decode(value));
    decoder.feed(cbor::hex_decode("0102"));
    CHECK(!decoder.try_decode(value));
    decoder.feed(cbor::hex_decode("420304ff"));
    CHECK(decoder.try_decode(value));
    CHECK(value.bytes() == expected_four_bytes);
    decoder.finish();
}

void test_indefinite_safety_and_limits() {
    CHECK_ERROR_CODE(decode_hex("5f6141ff"), InvalidIndefiniteChunk);
    CHECK_ERROR_CODE(decode_hex("5f5f4100ffff"), InvalidIndefiniteChunk);
    CHECK_ERROR_CODE(decode_hex("7f61ffff"), InvalidUtf8);
    CHECK_ERROR_CODE(decode_hex("62c328"), InvalidUtf8);
    CHECK_ERROR_CODE(decode_hex("63eda080"), InvalidUtf8);
    CHECK_ERROR_CODE(cbor::Value::text(std::string("\xed\xa0\x80", 3)),
                      InvalidUtf8);

    cbor::Bytes deep_array;
    constexpr int deep_count = 200;
    for (int index = 0; index < deep_count; ++index) {
        deep_array.push_back(0x81U);
    }
    deep_array.push_back(0x00U);

    cbor::Limits shallow_limits;
    shallow_limits.max_depth = 16;
    cbor::DecodeOptions shallow_options;
    shallow_options.limits = shallow_limits;
    CHECK_ERROR_CODE(cbor::decode(deep_array, shallow_options), DepthLimit);
    CHECK_ERROR_CODE(cbor::decode(deep_array), DepthLimit);

    cbor::Limits string_limits;
    string_limits.max_string_bytes = 4;
    cbor::DecodeOptions string_options;
    string_options.limits = string_limits;
    CHECK_ERROR_CODE(
        cbor::decode(hex_bytes("4a0102030405060708090a"), string_options),
        SizeLimit);
    CHECK_ERROR_CODE(
        cbor::decode(hex_bytes("5f4301020343040506ff"), string_options),
        SizeLimit);

    cbor::Limits item_limits;
    item_limits.max_items = 2;
    cbor::DecodeOptions item_options;
    item_options.limits = item_limits;
    CHECK_ERROR_CODE(cbor::decode(hex_bytes("83010203"), item_options),
                    ItemLimit);
    CHECK_ERROR_CODE(cbor::decode(hex_bytes("a3010203040506"), item_options),
                    ItemLimit);

    CHECK_ERROR_CODE(decode_hex("8201"), Truncated);
    CHECK_ERROR_CODE(decode_hex("440102"), Truncated);

    cbor::Limits stream_limits;
    stream_limits.max_object_bytes = 8;
    cbor::StreamDecoder limited_stream(stream_limits);
    CHECK_ERROR_CODE(limited_stream.feed(cbor::Bytes(16, 0x01U)), SizeLimit);

    cbor::Limits document_limits;
    document_limits.max_object_bytes = 4;
    cbor::DecodeOptions document_options;
    document_options.limits = document_limits;
    CHECK_ERROR_CODE(
        cbor::decode(hex_bytes("450102030405"), document_options), SizeLimit);

    cbor::StreamDecoder truncated_stream;
    truncated_stream.feed(cbor::hex_decode("8201"));
    Value ignored;
    CHECK(!truncated_stream.try_decode(ignored));
    CHECK_ERROR_CODE(truncated_stream.finish(), Truncated);
}

} // namespace

int main() {
    run_test("RFC 8949 Appendix A integers and boundary negatives",
             test_rfc8949_appendix_a_integers);
    run_test("RFC 8949 Appendix A strings, containers, tags and floats",
             test_rfc8949_appendix_a_strings_containers_tags_floats);
    run_test("float16 bit conversion boundaries", test_float16_bit_boundaries);
    run_test("deterministic encoding and canonical validation",
             test_deterministic_encoding);
    run_test("deterministic non-preferred and map rejection",
             test_deterministic_rejection);
    run_test("streaming fragmented indefinite reassembly",
             test_streaming_indefinite_reassembly);
    run_test("indefinite parsing safety and resource limits",
             test_indefinite_safety_and_limits);

    std::printf("\n%d checks executed, %d failures\n",
                g_check_count, g_failure_count);
    return g_failure_count == 0 ? 0 : 1;
}
