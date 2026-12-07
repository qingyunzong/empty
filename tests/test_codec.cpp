#include "gv_test.hpp"

#include <limits>

using namespace gv;
using namespace gvtest;

static void check_pack_hex(const std::string& signature, const Value& value,
                           const std::string& expected_hex) {
  std::vector<std::uint8_t> actual = pack(signature, value);
  std::vector<std::uint8_t> expected = unhex(expected_hex);
  GV_CHECK_MSG(actual == expected,
               "signature " + signature + " expected [" + expected_hex +
                   "] got [" + hex(actual) + "]");
  expect_valid(actual, signature);
}

TEST_CASE("codec.all_scalar_roundtrip") {
  struct Case {
    const char* sig;
    Value value;
  };
  const Case cases[] = {
      {"b", Value::boolean(false)},
      {"b", Value::boolean(true)},
      {"y", Value::byte(0)},
      {"y", Value::byte(0xAB)},
      {"y", Value::byte(255)},
      {"n", Value::int16(-32768)},
      {"n", Value::int16(-2)},
      {"n", Value::int16(0)},
      {"n", Value::int16(32767)},
      {"q", Value::uint16(0)},
      {"q", Value::uint16(0x1234)},
      {"q", Value::uint16(65535)},
      {"i", Value::int32(-2147483647 - 1)},
      {"i", Value::int32(0x11223344)},
      {"i", Value::int32(2147483647)},
      {"u", Value::uint32(0)},
      {"u", Value::uint32(0x55667788u)},
      {"u", Value::uint32(0xFFFFFFFFu)},
      {"x", Value::int64(-1)},
      {"x", Value::int64(0x1122334455667788LL)},
      {"x", Value::int64(std::numeric_limits<std::int64_t>::min())},
      {"t", Value::uint64(0)},
      {"t", Value::uint64(0x99AABBCCDDEEFF00ULL)},
      {"t", Value::uint64(0xFFFFFFFFFFFFFFFFULL)},
      {"d", Value::double_(0.0)},
      {"d", Value::double_(-2.5)},
      {"d", Value::double_(1e300)},
      {"d", Value::double_(std::numeric_limits<double>::quiet_NaN())},
      {"s", Value::string("")},
      {"s", Value::string("hello")},
      {"s", Value::string("中文路线 🎉")},
      {"o", Value::string("/org/freedesktop/DBus")},
      {"g", Value::string("(si)")},
      {"g", Value::string("a{sv}")},
  };
  for (const Case& c : cases) {
    Value decoded = round_trip(c.sig, c.value);
    GV_CHECK_MSG(decoded == c.value,
                 std::string("round-trip mismatch for ") + c.sig);
  }
}

TEST_CASE("codec.golden_fixed_and_scalar_bytes") {
  // Vectors captured byte-for-byte from the system GLib GVariant serializer
  // (via libglib ctypes) for all fixed-layout cases; the kernel must emit the
  // identical little-endian / alignment / padding bytes.
  check_pack_hex("b", Value::boolean(1), "01");
  check_pack_hex("y", Value::byte(0xAB), "ab");
  check_pack_hex("n", Value::int16(-2), "fe ff");
  check_pack_hex("q", Value::uint16(0x1234), "34 12");
  check_pack_hex("i", Value::int32(0x11223344), "44 33 22 11");
  check_pack_hex("u", Value::uint32(0x55667788), "88 77 66 55");
  check_pack_hex("x", Value::int64(0x1122334455667788LL),
                 "88 77 66 55 44 33 22 11");
  check_pack_hex("t", Value::uint64(0x99AABBCCDDEEFF00ULL),
                 "00 ff ee dd cc bb aa 99");
  check_pack_hex("d", Value::double_(1.0),
                 "00 00 00 00 00 00 f0 3f");
  check_pack_hex("d", Value::double_(-2.5),
                 "00 00 00 00 00 00 04 c0");
  check_pack_hex("s", Value::string("hi"), "68 69 00");
  check_pack_hex("o", Value::string("/org/foo/Bar"),
                 "2f 6f 72 67 2f 66 6f 6f 2f 42 61 72 00");
  check_pack_hex("g", Value::string("(si)"), "28 73 69 29 00");
  check_pack_hex("()", Value::tuple({}), "00");

  check_pack_hex("(iy)", Value::tuple({Value::int32(0x11223344),
                                      Value::byte(0xAB)}),
                 "44 33 22 11 ab 00 00 00");
  check_pack_hex("(yi)", Value::tuple({Value::byte(0xAB),
                                      Value::int32(0x11223344)}),
                 "ab 00 00 00 44 33 22 11");
  check_pack_hex("(yx)", Value::tuple({Value::byte(0xAB),
                                      Value::int64(static_cast<std::int64_t>(
                                          0x0102030405060708ULL))}),
                 "ab 00 00 00 00 00 00 00 08 07 06 05 04 03 02 01");
  check_pack_hex("(bynqiuxtd)",
                 Value::tuple({Value::boolean(1), Value::byte(0xAB),
                               Value::int16(-2), Value::uint16(0x1234),
                               Value::int32(0x11223344),
                               Value::uint32(0x55667788u),
                               Value::int64(-1),
                               Value::uint64(0x99AABBCCDDEEFF00ULL),
                               Value::double_(-2.5)}),
                 "01 ab fe ff 34 12 00 00 44 33 22 11 88 77 66 55 "
                 "ff ff ff ff ff ff ff ff 00 ff ee dd cc bb aa 99 "
                 "00 00 00 00 00 00 04 c0");
  check_pack_hex("ai",
                 Value::array({Value::int32(1), Value::int32(2),
                               Value::int32(3)}),
                 "01 00 00 00 02 00 00 00 03 00 00 00");
  check_pack_hex("a(iy)",
                 Value::array({Value::tuple({Value::int32(1),
                                             Value::byte(0xAA)}),
                               Value::tuple({Value::int32(2),
                                             Value::byte(0xBB)})}),
                 "01 00 00 00 aa 00 00 00 02 00 00 00 bb 00 00 00");
}

TEST_CASE("codec.maybe_semantics") {
  std::vector<std::uint8_t> none_mi = pack("mi", Value::maybe_none());
  GV_CHECK(none_mi.empty());  // nothing -> zero bytes (matches GLib)
  expect_valid(none_mi, "mi");
  Value decoded_none = round_trip("mi", Value::maybe_none());
  GV_CHECK(decoded_none.maybe_is_none());

  check_pack_hex("mi", Value::maybe_some(Value::int32(7)), "07 00 00 00");
  Value some_mi = round_trip("mi", Value::maybe_some(Value::int32(7)));
  GV_CHECK(!some_mi.maybe_is_none());
  GV_CHECK_EQ(some_mi.maybe_value().as_i32(), 7);

  Value ms = round_trip("ms", Value::maybe_some(Value::string("x")));
  GV_CHECK_EQ(ms.maybe_value().as_string(), "x");
  GV_CHECK(round_trip("ms", Value::maybe_none()).maybe_is_none());

  Value nested = round_trip(
      "mmi", Value::maybe_some(Value::maybe_some(Value::int32(3))));
  GV_CHECK(!nested.maybe_is_none());
  GV_CHECK(!nested.maybe_value().maybe_is_none());
  GV_CHECK_EQ(nested.maybe_value().maybe_value().as_i32(), 3);

  // Array of maybes with a zero-length `nothing` element: equal end offsets.
  Value ami = round_trip(
      "ami", Value::array({Value::maybe_some(Value::int32(1)),
                           Value::maybe_none(),
                           Value::maybe_some(Value::int32(3))}));
  const auto& elements = ami.as_array();
  GV_CHECK_EQ(elements.size(), 3u);
  GV_CHECK(!elements[0].maybe_is_none());
  GV_CHECK(elements[1].maybe_is_none());
  GV_CHECK_EQ(elements[2].maybe_value().as_i32(), 3);
  check_pack_hex("ami",
                 Value::array({Value::maybe_some(Value::int32(1)),
                               Value::maybe_none(),
                               Value::maybe_some(Value::int32(3))}),
                 "01 00 00 00 03 00 00 00 08 04 04");
}

TEST_CASE("codec.variant_layout_and_depth") {
  // v <- s "x" is exactly body "x\0" + separator NUL + signature 's'.
  check_pack_hex("v", Value::variant("s", Value::string("x")),
                 "78 00 00 73");

  Value vi = round_trip("v", Value::variant("i", Value::int32(-9)));
  GV_CHECK_EQ(vi.variant_signature(), "i");
  GV_CHECK_EQ(vi.variant_value().as_i32(), -9);

  Value va = round_trip(
      "v", Value::variant("as", Value::array(
                                    {Value::string("a"), Value::string("bb")})));
  GV_CHECK_EQ(va.variant_signature(), "as");
  GV_CHECK_EQ(va.variant_value().as_array().size(), 2u);

  // Nested variant chain of depth 12.
  Value deep = Value::variant("s", Value::string("core"));
  for (int i = 0; i < 12; ++i) deep = Value::variant("v", std::move(deep));
  Value decoded = round_trip("v", deep);
  GV_CHECK(decoded == deep);

  // Depth limit is enforced through validate/decode options.
  Value chain5 = Value::variant("s", Value::string("x"));
  for (int i = 0; i < 5; ++i) chain5 = Value::variant("v", std::move(chain5));
  std::vector<std::uint8_t> bytes = pack("v", chain5);
  ValidateOptions strict;
  strict.max_variant_depth = 4;
  expect_invalid(bytes, "v", ErrorCode::VariantDepth, strict);
  ValidateOptions relaxed;
  relaxed.max_variant_depth = 8;
  expect_valid(bytes, "v", relaxed);
}

TEST_CASE("codec.composite_message_roundtrips") {
  Value dict_message = Value::array({
      Value::dict_entry(Value::string("method"),
                        Value::variant("s", Value::string("Ping"))),
      Value::dict_entry(Value::string("count"),
                        Value::variant("u", Value::uint32(7))),
      Value::dict_entry(Value::string("flags"),
                        Value::variant("as", Value::array({
                                                 Value::string("urgent"),
                                                 Value::string("retry"),
                                             }))),
  });
  Value decoded = round_trip("a{sv}", dict_message);
  GV_CHECK(decoded == dict_message);

  Value nested_tuples =
      Value::tuple({Value::tuple({Value::string("x"), Value::int32(1)}),
                    Value::tuple({Value::double_(1.5), Value::boolean(true)})});
  GV_CHECK(round_trip("((si)(db))", nested_tuples) == nested_tuples);

  Value array_of_arrays = Value::array({
      Value::array({Value::string("a")}),
      Value::array({Value::string("bb"), Value::string("ccc")}),
      Value::array({}),
  });
  GV_CHECK(round_trip("aas", array_of_arrays) == array_of_arrays);

  Value fixed_dict_array = Value::array({
      Value::dict_entry(Value::uint32(1), Value::int32(-1)),
      Value::dict_entry(Value::uint32(2), Value::int32(-2)),
  });
  GV_CHECK(round_trip("a{ui}", fixed_dict_array) == fixed_dict_array);

  Value tuple_of_arrays = Value::tuple(
      {Value::array({Value::string("only")}),
       Value::array({Value::int64(1), Value::int64(2), Value::int64(3)})});
  GV_CHECK(round_trip("(asax)", tuple_of_arrays) == tuple_of_arrays);

  // Empty containers and single-member variable tuples.
  GV_CHECK(pack("as", Value::array({})).empty());
  GV_CHECK(round_trip("as", Value::array({})) == Value::array({}));
  GV_CHECK(round_trip("a{sv}", Value::array({})) == Value::array({}));
  GV_CHECK(round_trip("(s)", Value::tuple({Value::string("")})) ==
           Value::tuple({Value::string("")}));
}

TEST_CASE("codec.deterministic_and_type_errors") {
  Value message = Value::array({Value::dict_entry(
      Value::string("k"), Value::variant("i", Value::int32(42)))});
  std::vector<std::uint8_t> first = pack("a{sv}", message);
  std::vector<std::uint8_t> second = pack("a{sv}", message);
  GV_CHECK_EQ(first, second);

  GV_CHECK_THROW(pack("i", Value::string("not-an-int")), PackError);
  PackResult bad_sig = pack_signature("not-a-signature", Value::boolean(true));
  GV_CHECK(!bad_sig.ok);
  PackResult mismatch = pack_signature("u", Value::string("x"));
  GV_CHECK(!mismatch.ok);

  // decode_value on malformed bytes returns a structured failure.
  ParseResult int_type = parse_type("i");
  DecodeResult bad = decode_value(ByteSpan(unhex("01 02")), int_type.type);
  GV_CHECK(!bad.ok);
  GV_CHECK_EQ(bad.code, ErrorCode::Truncated);
}
