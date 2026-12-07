#include "gv_test.hpp"

#include <string>
#include <vector>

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

TEST_CASE("framing.reverse_order_golden_vectors") {
  // a s ["a","bb","ccc"]: member bodies are identical to GVariant; the tail
  // table stores E_2,E_1,E_0 (reverse) = 09 05 02 (standard GVariant would
  // store 02 05 09 forward with a self-anchor).
  check_pack_hex("as",
                 Value::array({Value::string("a"), Value::string("bb"),
                               Value::string("ccc")}),
                 "61 00 62 62 00 63 63 63 00 09 05 02");
  expect_valid(unhex("61 00 62 62 00 63 63 63 00 09 05 02"), "as");

  // (s,i) ("hi",42): s body + zero pad to align i at 4 + i32 + single
  // reverse slot E0=3.
  check_pack_hex("(si)",
                 Value::tuple({Value::string("hi"), Value::int32(42)}),
                 "68 69 00 00 2a 00 00 00 03");

  // (s,s) ("a","bb"): ends 2 and 5; reverse table 05 02.
  check_pack_hex("(ss)",
                 Value::tuple({Value::string("a"), Value::string("bb")}),
                 "61 00 62 62 00 05 02");

  // {s,v}: key "k" (E0=2), variant v<-s "x" = 78 00 00 73 (E1=6);
  // reverse table 06 02.
  check_pack_hex("{sv}",
                 Value::dict_entry(Value::string("k"),
                                   Value::variant("s", Value::string("x"))),
                 "6b 00 78 00 00 73 06 02");

  // Tuple with a variable member after a fixed 8-byte member: (x,s).
  // x@0..8; s "z\0" @8..10 (E0=10); k=1 table 0a.
  check_pack_hex("(xs)",
                 Value::tuple({Value::int64(1), Value::string("z")}),
                 "01 00 00 00 00 00 00 00 7a 00 0a");
}

TEST_CASE("framing.width_selector_boundaries") {
  GV_CHECK_EQ(offset_width_for_size(0), 1u);
  GV_CHECK_EQ(offset_width_for_size(255), 1u);
  GV_CHECK_EQ(offset_width_for_size(256), 2u);
  GV_CHECK_EQ(offset_width_for_size(65535), 2u);
  GV_CHECK_EQ(offset_width_for_size(65536), 4u);
  GV_CHECK_EQ(offset_width_for_size(0xFFFFFFFFULL), 4u);
  GV_CHECK_EQ(offset_width_for_size(0x100000000ULL), 8u);
  GV_CHECK_EQ(offset_width_for_size(UINT64_MAX), 8u);

  // Trial-and-error fixed point used by the packer: body B + k slots.
  GV_CHECK_EQ(choose_frame_width(240, 15), 1u);  // B+k == 255
  GV_CHECK_EQ(choose_frame_width(240, 16), 2u);  // B+k == 256
  GV_CHECK_EQ(choose_frame_width(65021, 257), 2u);  // B+2k == 65535
  GV_CHECK_EQ(choose_frame_width(65024, 256), 4u);  // B+2k == 65536
  // 4 -> 8 transition without allocating 4 GiB.
  GV_CHECK_EQ(choose_frame_width(0xFFFFFFFBULL, 1), 4u);  // B+4 == 2^32-1
  GV_CHECK_EQ(choose_frame_width(0xFFFFFFFCULL, 1), 8u);  // B+4 == 2^32

  // Width-8 little-endian encode/decode path.
  std::vector<std::uint8_t> buf;
  write_le(buf, 0x1122334455667788ULL, 8);
  GV_CHECK_EQ(buf, unhex("88 77 66 55 44 33 22 11"));
  std::uint64_t read_back = 0;
  GV_CHECK(ByteSpan(buf).read_le(0, 8, read_back));
  GV_CHECK_EQ(read_back, 0x1122334455667788ULL);
}

static std::string repeated(char ch, std::size_t n) {
  return std::string(n, ch);
}

TEST_CASE("framing.width_transition_1_to_2_at_255") {
  const std::size_t k = 15;
  const std::size_t len = 15;  // each s body = len+1 = 16; B = 240
  std::vector<Value> elements;
  for (std::size_t i = 0; i < k; ++i) {
    elements.push_back(Value::string(repeated(static_cast<char>('A' + i), len)));
  }
  std::vector<std::uint8_t> bytes = pack("as", Value::array(std::move(elements)));
  GV_CHECK_EQ(bytes.size(), 255u);  // B(240) + 15*1
  GV_CHECK_EQ(bytes[240], 0xF0);    // anchor E_14 == B == 240 (u8)
  GV_CHECK_EQ(bytes[254], 16);      // E_0 == 16 in the tail slot
  expect_valid(bytes, "as");

  ParseResult type = parse_type("as");
  ArrayReader array(ByteSpan(bytes), type.type.child());
  GV_CHECK(array.ok());
  GV_CHECK_EQ(array.size(), k);
  for (std::size_t i = 0; i < k; ++i) {
    Reader member = array.at(i);
    std::string_view text = member.read_string();
    GV_CHECK_EQ(text.size(), len);
    GV_CHECK_EQ(text[0], static_cast<char>('A' + i));
  }
}

TEST_CASE("framing.width_transition_2_at_256") {
  const std::size_t k = 16;
  const std::size_t len = 14;  // body each 15; B = 240
  std::vector<Value> elements;
  for (std::size_t i = 0; i < k; ++i) {
    elements.push_back(Value::string(repeated(static_cast<char>('a' + (i % 26)), len)));
  }
  std::vector<std::uint8_t> bytes = pack("as", Value::array(std::move(elements)));
  GV_CHECK_EQ(bytes.size(), 272u);  // B(240) + 16*2
  GV_CHECK_EQ(bytes[240], 0xF0);    // anchor u16 LE == 240
  GV_CHECK_EQ(bytes[241], 0x00);
  GV_CHECK_EQ(bytes[270], 15);      // E_0 == 15
  GV_CHECK_EQ(bytes[271], 0x00);
  expect_valid(bytes, "as");

  ParseResult type = parse_type("as");
  ArrayReader array(ByteSpan(bytes), type.type.child());
  GV_CHECK(array.ok());
  GV_CHECK_EQ(array.size(), k);
  Reader last = array.at(k - 1);
  GV_CHECK_EQ(last.read_string().size(), len);
  Reader first = array.at(0);
  GV_CHECK_EQ(first.read_string().size(), len);
}

TEST_CASE("framing.width_transition_2_to_4_at_65535") {
  const std::size_t k = 257;
  const std::size_t len = 252;  // body each 253; B = 65021
  std::vector<Value> elements;
  for (std::size_t i = 0; i < k; ++i) {
    elements.push_back(Value::string(repeated('x', len)));
  }
  Value payload = Value::array(std::move(elements));
  std::vector<std::uint8_t> bytes = pack("as", payload);
  GV_CHECK_EQ(bytes.size(), 65535u);  // B + 2*k == 65535 (max u16 boundary)
  // Anchor u16 at table base B = 65021 = 0xFDFD.
  GV_CHECK_EQ(bytes[65021], 0xFD);
  GV_CHECK_EQ(bytes[65022], 0xFD);
  expect_valid(bytes, "as");
  GV_CHECK(round_trip("as", payload) == payload);

  ParseResult type = parse_type("as");
  ArrayReader array(ByteSpan(bytes), type.type.child());
  GV_CHECK(array.ok());
  GV_CHECK_EQ(array.size(), k);
  GV_CHECK_EQ(array.at(0).read_string().size(), len);
  GV_CHECK_EQ(array.at(k - 1).read_string().size(), len);
}

TEST_CASE("framing.width_4_byte_table_at_65536") {
  const std::size_t k = 256;
  const std::size_t len = 253;  // body each 254; B = 65024
  std::vector<Value> elements;
  for (std::size_t i = 0; i < k; ++i) {
    elements.push_back(Value::string(repeated('y', len)));
  }
  std::vector<std::uint8_t> bytes = pack("as", Value::array(std::move(elements)));
  GV_CHECK_EQ(bytes.size(), 66048u);  // B + 4*k
  // Anchor u32 at B = 65024 = 0x0000FE00 -> LE 00 fe 00 00.
  GV_CHECK_EQ(bytes[65024], 0x00);
  GV_CHECK_EQ(bytes[65025], 0xFE);
  GV_CHECK_EQ(bytes[65026], 0x00);
  GV_CHECK_EQ(bytes[65027], 0x00);
  // E_0 == 254 in the final u32 slot.
  GV_CHECK_EQ(bytes[66044], 0xFE);
  GV_CHECK_EQ(bytes[66045], 0x00);
  GV_CHECK_EQ(bytes[66046], 0x00);
  GV_CHECK_EQ(bytes[66047], 0x00);
  expect_valid(bytes, "as");

  ParseResult type = parse_type("as");
  ArrayReader array(ByteSpan(bytes), type.type.child());
  GV_CHECK(array.ok());
  GV_CHECK_EQ(array.size(), k);
  GV_CHECK_EQ(array.at(123).read_string().size(), len);
  GV_CHECK_EQ(array.at(255).read_string().size(), len);
}

TEST_CASE("framing.nested_containers_each_have_tables") {
  Value nested = Value::array({
      Value::array({Value::string("a"), Value::string("bb")}),
      Value::array({Value::string("ccc")}),
      Value::array({}),
  });
  std::vector<std::uint8_t> bytes = pack("aas", nested);
  expect_valid(bytes, "aas");
  Value decoded = round_trip("aas", nested);
  GV_CHECK(decoded == nested);

  ParseResult type = parse_type("aas");
  Reader root(ByteSpan(bytes), type.type);
  ArrayReader outer = root.array();
  GV_CHECK_EQ(outer.size(), 3u);
  ArrayReader inner0 = outer.at(0).array();
  ArrayReader inner1 = outer.at(1).array();
  ArrayReader inner2 = outer.at(2).array();
  GV_CHECK_EQ(inner0.size(), 2u);
  GV_CHECK_EQ(inner1.size(), 1u);
  GV_CHECK_EQ(inner2.size(), 0u);
  GV_CHECK_EQ(inner0.at(1).read_string(), std::string_view("bb"));
  GV_CHECK_EQ(inner1.at(0).read_string(), std::string_view("ccc"));

  // Dict array with nested variant arrays (the bus message shape).
  Value msg = Value::array({Value::dict_entry(
      Value::string("xs"),
      Value::variant("as", Value::array({Value::string("p"),
                                         Value::string("q")})))});
  std::vector<std::uint8_t> msg_bytes = pack("a{sv}", msg);
  expect_valid(msg_bytes, "a{sv}");
  GV_CHECK(round_trip("a{sv}", msg) == msg);
}

TEST_CASE("framing.zero_copy_views_point_into_source_buffer") {
  std::vector<Value> elements;
  for (int i = 0; i < 64; ++i) {
    elements.push_back(Value::string("item-" + std::to_string(i)));
  }
  std::vector<std::uint8_t> bytes = pack("as", Value::array(std::move(elements)));
  ParseResult type = parse_type("as");
  ArrayReader array(ByteSpan(bytes), type.type.child());
  GV_CHECK(array.ok());
  for (std::size_t i = 0; i < 64; ++i) {
    std::string_view text = array.at(i).read_string();
    const std::uint8_t* begin = reinterpret_cast<const std::uint8_t*>(text.data());
    const std::uint8_t* end = begin + text.size();
    GV_CHECK_MSG(begin >= bytes.data() && end <= bytes.data() + bytes.size(),
                 "accessor string must point inside the wire buffer");
    const std::string expected = "item-" + std::to_string(i);
    GV_CHECK(text == expected);
  }
}
