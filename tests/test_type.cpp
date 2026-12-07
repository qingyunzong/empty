#include "gv_test.hpp"

using namespace gv;

// Compile-time derivation of scalar natural alignment / fixed size.
static_assert(scalar_alignment('b') == 1, "");
static_assert(scalar_alignment('y') == 1, "");
static_assert(scalar_alignment('n') == 2, "");
static_assert(scalar_alignment('q') == 2, "");
static_assert(scalar_alignment('i') == 4, "");
static_assert(scalar_alignment('u') == 4, "");
static_assert(scalar_alignment('x') == 8, "");
static_assert(scalar_alignment('t') == 8, "");
static_assert(scalar_alignment('d') == 8, "");
static_assert(scalar_alignment('s') == 1, "");
static_assert(scalar_fixed_size('i') == 4, "");
static_assert(scalar_fixed_size('x') == 8, "");
static_assert(scalar_fixed_size('s') == 0, "");
static_assert(offset_width_for_size(255) == 1, "");
static_assert(offset_width_for_size(256) == 2, "");
static_assert(offset_width_for_size(65535) == 2, "");
static_assert(offset_width_for_size(65536) == 4, "");
static_assert(offset_width_for_size(0xFFFFFFFFULL) == 4, "");
static_assert(offset_width_for_size(0x100000000ULL) == 8, "");

static Type must_parse(std::string_view sig) {
  ParseResult result = parse_type(sig);
  GV_CHECK_MSG(result.ok, std::string("parse failed for '") +
                              std::string(sig) + "': " + result.error);
  return std::move(result.type);
}

TEST_CASE("type.scalar_properties") {
  struct Expect {
    char letter;
    TypeKind kind;
    std::size_t align;
    bool fixed;
    std::size_t size;
  };
  const Expect cases[] = {
      {'b', TypeKind::Bool, 1, true, 1},
      {'y', TypeKind::Byte, 1, true, 1},
      {'n', TypeKind::Int16, 2, true, 2},
      {'q', TypeKind::UInt16, 2, true, 2},
      {'i', TypeKind::Int32, 4, true, 4},
      {'u', TypeKind::UInt32, 4, true, 4},
      {'x', TypeKind::Int64, 8, true, 8},
      {'t', TypeKind::UInt64, 8, true, 8},
      {'d', TypeKind::Double, 8, true, 8},
      {'s', TypeKind::String, 1, false, 0},
      {'o', TypeKind::ObjectPath, 1, false, 0},
      {'g', TypeKind::Signature, 1, false, 0},
      {'v', TypeKind::Variant, 1, false, 0},
  };
  for (const Expect& e : cases) {
    std::string sig(1, e.letter);
    Type t = must_parse(sig);
    GV_CHECK_EQ(static_cast<int>(t.kind), static_cast<int>(e.kind));
    GV_CHECK_EQ(t.align(), e.align);
    GV_CHECK_EQ(t.is_fixed(), e.fixed);
    GV_CHECK_EQ(t.size(), e.size);
    GV_CHECK_EQ(t.to_string(), sig);
  }
}

TEST_CASE("type.maybe_array_alignment") {
  Type mi = must_parse("mi");
  GV_CHECK_EQ(static_cast<int>(mi.kind), static_cast<int>(TypeKind::Maybe));
  GV_CHECK_EQ(mi.align(), 4u);
  GV_CHECK(!mi.is_fixed());  // nothing encodes as zero bytes
  GV_CHECK_EQ(mi.child().kind, TypeKind::Int32);

  Type ms = must_parse("ms");
  GV_CHECK_EQ(ms.align(), 1u);
  GV_CHECK(!ms.is_fixed());

  Type mas = must_parse("mas");  // m(a s)
  GV_CHECK_EQ(mas.align(), 1u);
  GV_CHECK_EQ(mas.child().kind, TypeKind::Array);
  GV_CHECK(!mas.child().child().is_fixed());

  Type ai = must_parse("ai");
  GV_CHECK_EQ(ai.align(), 4u);  // array alignment = element alignment
  GV_CHECK(!ai.is_fixed());     // count is runtime data
  GV_CHECK(ai.child().is_fixed());
  GV_CHECK(!ai.has_frame_table());  // fixed elements: dense stride

  Type as = must_parse("as");
  GV_CHECK_EQ(as.align(), 1u);
  GV_CHECK(!as.child().is_fixed());
  GV_CHECK(as.has_frame_table());

  Type ax = must_parse("ax");
  GV_CHECK_EQ(ax.align(), 8u);
  GV_CHECK(!ax.has_frame_table());
}

TEST_CASE("type.tuple_layout_and_padding") {
  Type iy = must_parse("(iy)");
  GV_CHECK(iy.is_fixed());
  GV_CHECK_EQ(iy.align(), 4u);
  GV_CHECK_EQ(iy.size(), 8u);  // i@0..4, y@4, 3 trailing pad to align 4

  Type yi = must_parse("(yi)");
  GV_CHECK(yi.is_fixed());
  GV_CHECK_EQ(yi.size(), 8u);  // y@0 + 3 pad, i@4..8

  Type yyi = must_parse("(yyi)");
  GV_CHECK_EQ(yyi.size(), 8u);

  Type ix = must_parse("(ix)");
  GV_CHECK_EQ(ix.align(), 8u);
  GV_CHECK_EQ(ix.size(), 16u);  // i@0, 4 pad, x@8..16

  Type xi = must_parse("(xi)");
  GV_CHECK_EQ(xi.size(), 16u);  // x@0..8, i@8..12, 4 trailing pad

  Type yx = must_parse("(yx)");
  GV_CHECK_EQ(yx.size(), 16u);  // y@0, 7 pad, x@8..16

  Type unit = must_parse("()");
  GV_CHECK(unit.is_fixed());
  GV_CHECK_EQ(unit.align(), 1u);
  GV_CHECK_EQ(unit.size(), 1u);  // GVariant unit byte
  GV_CHECK_EQ(unit.members().size(), 0u);

  Type is_tuple = must_parse("(is)");
  GV_CHECK(!is_tuple.is_fixed());
  GV_CHECK(is_tuple.has_frame_table());
  GV_CHECK_EQ(is_tuple.static_frame_count(), 1u);  // only s is variable

  Type si_tuple = must_parse("(si)");
  GV_CHECK_EQ(si_tuple.static_frame_count(), 1u);

  Type ss = must_parse("(ss)");
  GV_CHECK_EQ(ss.static_frame_count(), 2u);

  Type mixed = must_parse("(bynqiuxtds)");
  GV_CHECK(!mixed.is_fixed());  // contains s
  GV_CHECK_EQ(mixed.static_frame_count(), 1u);
  GV_CHECK_EQ(mixed.align(), 8u);
}

TEST_CASE("type.dict_entry") {
  Type sv = must_parse("{sv}");
  GV_CHECK_EQ(static_cast<int>(sv.kind), static_cast<int>(TypeKind::DictEntry));
  GV_CHECK_EQ(sv.align(), 1u);  // key s alignment
  GV_CHECK(!sv.is_fixed());
  GV_CHECK(sv.has_frame_table());
  GV_CHECK_EQ(sv.static_frame_count(), 2u);
  GV_CHECK_EQ(sv.key().kind, TypeKind::String);
  GV_CHECK_EQ(sv.value().kind, TypeKind::Variant);
  GV_CHECK_EQ(sv.to_string(), "{sv}");

  Type iu = must_parse("{iu}");
  GV_CHECK(iu.is_fixed());
  GV_CHECK_EQ(iu.align(), 4u);
  GV_CHECK_EQ(iu.size(), 8u);
  GV_CHECK(!iu.has_frame_table());

  Type asv = must_parse("a{sv}");
  GV_CHECK_EQ(asv.kind, TypeKind::Array);
  GV_CHECK_EQ(asv.child().kind, TypeKind::DictEntry);
  GV_CHECK(asv.has_frame_table());

  Type aiu = must_parse("a{iu}");
  GV_CHECK(!aiu.has_frame_table());  // fixed dict entries -> dense stride
  GV_CHECK(aiu.child().is_fixed());
  GV_CHECK_EQ(aiu.child().size(), 8u);
  GV_CHECK(!aiu.child().has_frame_table());
}

TEST_CASE("type.deep_nesting_and_roundtrip_spelling") {
  const std::string signatures[] = {
      "b",        "y",       "n",        "q",          "i",
      "u",        "x",       "t",        "d",          "s",
      "o",        "g",       "v",        "mi",         "mms",
      "as",       "aai",     "(is)",     "(si)",       "(bynqiuxtd)",
      "{sv}",     "a{sv}",   "a{iu}",    "((is)(du))", "a(as)",
      "m(a{sv})", "av",      "a(ms)",
  };
  for (const std::string& sig : signatures) {
    Type t = must_parse(sig);
    GV_CHECK_EQ(t.to_string(), sig);
  }

  std::string deep = "(";
  for (int i = 0; i < 200; ++i) deep += "(";
  deep += "i";
  for (int i = 0; i < 200; ++i) deep += ")";
  deep += ")";
  ParseResult too_deep = parse_type(deep);
  GV_CHECK(!too_deep.ok);
}

TEST_CASE("type.invalid_signatures_rejected") {
  const std::string bad[] = {
      "",          "z",         "?",         "m",       "a",
      "(",         "(s",        "s)",        "{s}",     "{sss}",
      "{}",        "si",        "({})",      "m?",      "a$",
      "(s,)",      "{s}",       "a",         "(",       ")",
      "{",         "}",         "(s{)",      "{s(i}",   "mm",
      "va",        "()x",       "s i",       "\xff",
  };
  for (const std::string& sig : bad) {
    ParseResult result = parse_type(sig);
    GV_CHECK_MSG(!result.ok,
                 "expected rejection of signature '" + sig + "'");
  }
}

TEST_CASE("type.signature_sequence_parser") {
  std::vector<Type> types;
  std::string error;
  GV_CHECK(parse_signature("si", types, &error));
  GV_CHECK_EQ(types.size(), 2u);
  GV_CHECK_EQ(types[0].kind, TypeKind::String);
  GV_CHECK_EQ(types[1].kind, TypeKind::Int32);

  types.clear();
  GV_CHECK(parse_signature("", types));
  GV_CHECK_EQ(types.size(), 0u);

  GV_CHECK(!is_valid_signature_string("s("));
  GV_CHECK(is_valid_signature_string("a{sv}"));
  GV_CHECK(is_valid_type("(si)"));
  GV_CHECK(!is_valid_type("si"));  // sequence is not one type
}
