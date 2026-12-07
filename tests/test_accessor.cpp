#include "gv_test.hpp"

using namespace gv;
using namespace gvtest;

TEST_CASE("accessor.scalar_reads") {
  auto type_i = parse_type("i");
  std::vector<std::uint8_t> bytes = pack("i", Value::int32(0x11223344));
  Reader reader(ByteSpan(bytes), type_i.type);
  std::int32_t value = 0;
  GV_CHECK(reader.read_i32(value));
  GV_CHECK_EQ(value, static_cast<std::int32_t>(0x11223344));

  std::uint64_t big = 0;
  Type t_type = must_parse("t");
  std::vector<std::uint8_t> t_bytes = unhex("88 77 66 55 44 33 22 11");
  Reader t_reader(ByteSpan(t_bytes), t_type);
  GV_CHECK(t_reader.read_u64(big));
  GV_CHECK_EQ(big, 0x1122334455667788ULL);

  double d = 0;
  Type d_type = must_parse("d");
  std::vector<std::uint8_t> d_bytes =
      unhex("00 00 00 00 00 00 f0 3f");
  Reader d_reader(ByteSpan(d_bytes), d_type);
  GV_CHECK(d_reader.read_double(d));
  GV_CHECK_EQ(d, 1.0);

  // Truncated reads fail cleanly.
  std::vector<std::uint8_t> short_bytes = unhex("2a 00");
  Type short_type = must_parse("i");
  Reader short_reader(ByteSpan(short_bytes), short_type);
  GV_CHECK(!short_reader.read_i32(value));
  std::vector<std::uint8_t> bool_bytes = unhex("01");
  Type bool_type = must_parse("b");
  Reader bool_reader(ByteSpan(bool_bytes), bool_type);
  bool b = false;
  GV_CHECK(bool_reader.read_bool(b));
  GV_CHECK(b);
}

TEST_CASE("accessor.array_o1_indexing") {
  const std::vector<std::uint8_t> bytes =
      unhex("61 00 62 62 00 63 63 63 00 09 05 02");
  Type as_type = must_parse("as");
  ArrayReader array(ByteSpan(bytes), as_type.child());
  GV_CHECK(array.ok());
  GV_CHECK_EQ(array.size(), 3u);

  GV_CHECK_EQ(array.at(0).read_string(), std::string_view("a"));
  GV_CHECK_EQ(array.at(1).read_string(), std::string_view("bb"));
  GV_CHECK_EQ(array.at(2).read_string(), std::string_view("ccc"));

  // Out-of-range indices return a null Reader instead of touching memory.
  Reader bad = array.at(3);
  GV_CHECK(!bad.has_type());
  Reader far = array.at(1000000);
  GV_CHECK(!far.has_type());

  // Fixed-element arrays use the dense stride.
  std::vector<std::uint8_t> ints = pack("ai", Value::array(
      {Value::int32(10), Value::int32(20), Value::int32(30)}));
  Type ai_type = must_parse("ai");
  ArrayReader fixed(ByteSpan(ints), ai_type.child());
  GV_CHECK(fixed.ok());
  GV_CHECK_EQ(fixed.size(), 3u);
  std::int32_t v = 0;
  GV_CHECK(fixed.at(2).read_i32(v));
  GV_CHECK_EQ(v, 30);
  GV_CHECK(!fixed.at(3).has_type());
}

TEST_CASE("accessor.tuple_and_dict_members") {
  const std::vector<std::uint8_t> si_bytes =
      unhex("68 69 00 00 2a 00 00 00 03");
  Type si_type = must_parse("(si)");
  TupleReader tuple(ByteSpan(si_bytes), si_type);
  GV_CHECK(tuple.ok());
  GV_CHECK_EQ(tuple.size(), 2u);
  GV_CHECK_EQ(tuple.at(0).read_string(), std::string_view("hi"));
  std::int32_t answer = 0;
  GV_CHECK(tuple.at(1).read_i32(answer));
  GV_CHECK_EQ(answer, 42);
  GV_CHECK(!tuple.at(2).has_type());

  const std::vector<std::uint8_t> sv_bytes =
      unhex("6b 00 78 00 00 73 06 02");
  Type sv_type = must_parse("{sv}");
  TupleReader entry(ByteSpan(sv_bytes), sv_type);
  GV_CHECK(entry.ok());
  GV_CHECK_EQ(entry.size(), 2u);
  GV_CHECK_EQ(entry.at(0).read_string(), std::string_view("k"));
  VariantReader variant = entry.at(1).variant();
  GV_CHECK(variant.ok());
  GV_CHECK_EQ(variant.signature(), std::string_view("s"));
  GV_CHECK_EQ(variant.value().read_string(), std::string_view("x"));
}

TEST_CASE("accessor.maybe_and_variant_views") {
  Type mi_type = must_parse("mi");
  MaybeReader none_view(ByteSpan(), mi_type.child());
  GV_CHECK(none_view.is_none());

  std::vector<std::uint8_t> some_bytes = unhex("07 00 00 00");
  MaybeReader some_view(ByteSpan(some_bytes), mi_type.child());
  GV_CHECK(!some_view.is_none());
  std::int32_t v = 0;
  GV_CHECK(some_view.value().read_i32(v));
  GV_CHECK_EQ(v, 7);

  std::vector<std::uint8_t> variant_bytes = unhex("78 00 00 73");
  ByteSpan variant_span(variant_bytes);
  VariantReader variant(variant_span);
  GV_CHECK(variant.ok());
  GV_CHECK_EQ(variant.signature(), std::string_view("s"));
  GV_CHECK_EQ(variant.inner_type().kind, TypeKind::String);
  GV_CHECK_EQ(variant.value().read_string(), std::string_view("x"));

  // Malformed variant view reports not-ok rather than crashing.
  std::vector<std::uint8_t> bad_variant_bytes = unhex("78 00");
  ByteSpan bad_variant_span(bad_variant_bytes);
  VariantReader bad(bad_variant_span);
  GV_CHECK(!bad.ok());
}

TEST_CASE("accessor.arbitrary_slices_and_embedded_buffers") {
  // The accessor must work on any byte slice, including a sub-slice of a
  // larger caller-owned buffer with unrelated prefix bytes.
  std::vector<std::uint8_t> payload =
      pack("(si)", Value::tuple({Value::string("hi"), Value::int32(42)}));
  std::vector<std::uint8_t> embedded;
  embedded.insert(embedded.end(), {0xDE, 0xAD, 0xBE, 0xEF});
  embedded.insert(embedded.end(), payload.begin(), payload.end());
  embedded.push_back(0x5A);  // trailing garbage outside the sub-slice

  Type si_type = must_parse("(si)");
  ByteSpan whole(embedded);
  ByteSpan sub = whole.slice(4, payload.size());
  TupleReader tuple(sub, si_type);
  GV_CHECK(tuple.ok());
  GV_CHECK_EQ(tuple.at(0).read_string(), std::string_view("hi"));
  std::int32_t answer = 0;
  GV_CHECK(tuple.at(1).read_i32(answer));
  GV_CHECK_EQ(answer, 42);

  // A malformed/short variable array yields an unresolved view, no crash.
  std::vector<std::uint8_t> broken_bytes = unhex("61 00");
  Type broken_as = must_parse("as");
  ArrayReader broken(ByteSpan(broken_bytes), broken_as.child());
  GV_CHECK(!broken.ok());
  GV_CHECK_EQ(broken.size(), 0u);
  GV_CHECK(!broken.at(0).has_type());
}

TEST_CASE("accessor.bus_message_chain") {
  Value message = Value::array({
      Value::dict_entry(Value::string("method"),
                        Value::variant("s", Value::string("Ping"))),
      Value::dict_entry(Value::string("count"),
                        Value::variant("u", Value::uint32(7))),
  });
  std::vector<std::uint8_t> bytes = pack("a{sv}", message);
  Type type = must_parse("a{sv}");
  expect_valid(bytes, "a{sv}");

  Reader root(ByteSpan(bytes), type);
  ArrayReader dict = root.array();
  GV_CHECK_EQ(dict.size(), 2u);

  TupleReader first = dict.at(0).tuple();
  GV_CHECK_EQ(first.at(0).read_string(), std::string_view("method"));
  VariantReader v0 = first.at(1).variant();
  GV_CHECK_EQ(v0.signature(), std::string_view("s"));
  GV_CHECK_EQ(v0.value().read_string(), std::string_view("Ping"));

  TupleReader second = dict.at(1).tuple();
  GV_CHECK_EQ(second.at(0).read_string(), std::string_view("count"));
  VariantReader v1 = second.at(1).variant();
  GV_CHECK_EQ(v1.signature(), std::string_view("u"));
  std::uint32_t count = 0;
  GV_CHECK(v1.value().read_u32(count));
  GV_CHECK_EQ(count, 7u);
}
