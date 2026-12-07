#include "gv_test.hpp"

#include <cstdint>
#include <string>
#include <vector>

using namespace gv;
using namespace gvtest;

TEST_CASE("malformed.signature_errors") {
  const std::string bad_sigs[] = {
      "", "z", "?", "m", "a", "(", "(s", "s)", "{s}", "{sss}", "{}",
      "si", "({})", "m?", "a$", "(s,)", "{", "}", "(s{)", "{s(i}",
      "mm", "va", "()x", "s i", "\xff",
  };
  for (const std::string& sig : bad_sigs) {
    ValidationReport report = validate(ByteSpan(unhex("00")), sig);
    GV_CHECK_MSG(!report.ok, "bad signature accepted: '" + sig + "'");
    GV_CHECK_EQ(report.code, ErrorCode::BadSignature);
  }

  // The parser itself must reject and never crash on adversarial signatures.
  for (char filler : {'(', '{', 'm', 'a'}) {
    std::string deep(500, filler);
    ParseResult result = parse_type(deep);
    GV_CHECK(!result.ok);
  }
}

TEST_CASE("malformed.truncated_and_illegal_scalars") {
  expect_invalid(unhex("2a 00"), "i", ErrorCode::Truncated);
  expect_invalid(unhex(""), "i", ErrorCode::Truncated);
  expect_invalid(unhex("01 02 03"), "u", ErrorCode::Truncated);
  expect_invalid(unhex("01 02 03 04 05 06 07"), "x", ErrorCode::Truncated);
  expect_invalid(unhex("02"), "b", ErrorCode::BadBoolean);
  expect_invalid(unhex("ff"), "b", ErrorCode::BadBoolean);
}

TEST_CASE("malformed.string_violations") {
  // Missing trailing NUL on a root string slice.
  expect_invalid(unhex("61 62 63"), "s", ErrorCode::BadStringTerminator);

  // Canonical "abc\0" with the terminator overwritten.
  std::vector<std::uint8_t> no_term = pack("s", Value::string("abc"));
  GV_CHECK_EQ(no_term.back(), 0x00);
  no_term.back() = 0x01;
  expect_invalid(no_term, "s", ErrorCode::BadStringTerminator);

  // Embedded NUL before the terminator.
  expect_invalid(unhex("61 00 62 00"), "s",
                 ErrorCode::BadStringTerminator);

  // Invalid UTF-8 content.
  expect_invalid(unhex("ff fe 00"), "s", ErrorCode::BadUtf8);
  expect_invalid(unhex("e0 80 80 00"), "s", ErrorCode::BadUtf8);  // overlong

  // Object path not starting with '/'.
  expect_invalid(unhex("6e 6f 2f 70 61 74 68 00"), "o",
                 ErrorCode::BadObjectPath);

  // g payload whose content is not a valid type signature.
  expect_invalid(unhex("73 28 00"), "g", ErrorCode::BadSignatureContent);
}

TEST_CASE("malformed.nonzero_alignment_padding") {
  // (s,i) canonical: 68 69 00 [pad=00] 2a 00 00 00 | table 03.
  std::vector<std::uint8_t> si = unhex("68 69 00 00 2a 00 00 00 03");
  si[3] = 0x01;  // padding before the i32 member
  expect_invalid(si, "(si)", ErrorCode::BadAlignmentPadding);

  // Fixed tuple (i,y) with nonzero trailing padding.
  std::vector<std::uint8_t> iy = unhex("44 33 22 11 ab 00 00 00");
  iy[5] = 0x01;
  expect_invalid(iy, "(iy)", ErrorCode::BadAlignmentPadding);

  // Fixed tuple (y,i) with nonzero inter-member padding.
  std::vector<std::uint8_t> yi = unhex("ab 00 00 00 44 33 22 11");
  yi[1] = 0x07;
  expect_invalid(yi, "(yi)", ErrorCode::BadAlignmentPadding);

  // Padding inside a nested framed tuple element of an array.
  std::vector<std::uint8_t> nested =
      unhex("68 69 00 00 2a 00 00 00 03 09");  // a(si), one element
  nested[3] = 0x5A;
  expect_invalid(nested, "a(si)", ErrorCode::BadAlignmentPadding);
}

TEST_CASE("malformed.frame_offset_bounds_and_order") {
  // (ss) canonical: body 61 00 | 62 62 00 ; reverse table 05 02.
  std::vector<std::uint8_t> ss_oob = unhex("61 00 62 62 00 05 02");
  ss_oob[6] = 0x09;  // E_0 = 9 > body end B = 5
  expect_invalid(ss_oob, "(ss)", ErrorCode::FrameOutOfBounds);

  std::vector<std::uint8_t> ss_mono = unhex("61 00 62 62 00 05 02");
  ss_mono[5] = 0x01;  // logical E_1 = 1 < E_0 = 2 -> non-monotonic
  expect_invalid(ss_mono, "(ss)", ErrorCode::FrameNonMonotonic);

  // Variable array with a mutated middle offset (generic structural reject).
  std::vector<std::uint8_t> as_mono =
      unhex("61 00 62 62 00 63 63 63 00 09 05 02");
  as_mono[10] = 0x01;  // E_1 decreases below E_0 = 2
  expect_invalid(as_mono, "as");

  // Corrupt the reverse anchor word (first table word at body end).
  std::vector<std::uint8_t> as_anchor =
      unhex("61 00 62 62 00 63 63 63 00 09 05 02");
  as_anchor[9] = 0x00;
  expect_invalid(as_anchor, "as");

  // Tuple with four variable strings in a 2-byte slice: table cannot fit.
  expect_invalid(unhex("61 00"), "(ssss)", ErrorCode::FrameTruncated);

  // A standard forward-order GVariant table is not this dialect's canonical
  // reverse table and must be rejected.
  expect_invalid(unhex("61 00 62 62 00 63 63 63 00 02 05 09"), "as");
}

TEST_CASE("malformed.contradictory_tail_offset_width") {
  // Logical ["a","b","c"] payload that was framed with 2-byte offsets even
  // though the minimal canonical width for B=6,k=3 is 1.  The enlarged slice
  // (S=12 -> size rule says 2) is caught by the trial-and-error minimality
  // cross-check against body size and slot count.
  expect_invalid(unhex("61 00 62 00 63 00 06 00 04 00 02 00"), "as",
                 ErrorCode::WidthContradiction);

  // The mirror case: a payload at the 256 boundary encoded with 1-byte
  // offsets while the minimal fixed-point width is 2.
  const std::size_t k = 16;
  const std::size_t len = 14;
  std::vector<std::uint8_t> narrow;
  for (std::size_t i = 0; i < k; ++i) {
    const std::string part(len, 'a');
    narrow.insert(narrow.end(), part.begin(), part.end());
    narrow.push_back(0);
  }
  for (int j = static_cast<int>(k) - 1; j >= 0; --j) {
    write_le(narrow, static_cast<std::uint64_t>((j + 1) * (len + 1)), 1);
  }
  GV_CHECK_EQ(narrow.size(), 256u);
  expect_invalid(narrow, "as", ErrorCode::WidthContradiction);

  // Sanity: the genuinely canonical 2-byte payload at the same boundary is
  // accepted (covered in test_framing, re-checked here via direct pack).
  std::vector<Value> elements;
  for (std::size_t i = 0; i < k; ++i) {
    elements.push_back(Value::string(std::string(len, 'a')));
  }
  std::vector<std::uint8_t> canonical = pack("as", Value::array(std::move(elements)));
  GV_CHECK_EQ(canonical.size(), 272u);
  expect_valid(canonical, "as");
}

TEST_CASE("malformed.variant_structure_and_depth") {
  expect_invalid(unhex("78 00"), "v", ErrorCode::VariantSplit);
  expect_invalid(unhex("78 00 00"), "v", ErrorCode::VariantSplit);
  expect_invalid(unhex("00"), "v", ErrorCode::VariantSplit);

  // Separator present but the signature suffix is an incomplete signature.
  expect_invalid(unhex("78 00 00 6d"), "v", ErrorCode::BadSignature);
  // Signature suffix names i but the body before the separator is truncated.
  expect_invalid(unhex("01 00 00 00 69"), "v");

  // Exceed the default nested-variant depth limit (32).
  Value chain = Value::variant("s", Value::string("x"));
  for (int i = 0; i < 40; ++i) chain = Value::variant("v", std::move(chain));
  std::vector<std::uint8_t> deep_bytes = pack("v", chain);
  expect_invalid(deep_bytes, "v", ErrorCode::VariantDepth);

  // Custom limit is respected both ways.
  Value chain6 = Value::variant("s", Value::string("x"));
  for (int i = 0; i < 6; ++i) chain6 = Value::variant("v", std::move(chain6));
  std::vector<std::uint8_t> chain6_bytes = pack("v", chain6);
  ValidateOptions opts;
  opts.max_variant_depth = 3;
  expect_invalid(chain6_bytes, "v", ErrorCode::VariantDepth, opts);
  opts.max_variant_depth = 16;
  expect_valid(chain6_bytes, "v", opts);
}

TEST_CASE("malformed.fixed_array_shape") {
  expect_invalid(unhex("01 00 00 00 02"), "ai",
                 ErrorCode::FixedArrayShape);  // 5 % 4 != 0
  expect_invalid(unhex("01 00 00"), "ai", ErrorCode::FixedArrayShape);
  expect_invalid(unhex("01 00 02"), "aq", ErrorCode::FixedArrayShape);  // 3 % 2 != 0
}

TEST_CASE("malformed.random_bytes_never_crash") {
  // Deterministic xorshift fuzz over arbitrary slices and signatures.  The
  // validator must return a structured report for every input and never
  // perform an out-of-bounds read (also exercised under ASan in CI).
  std::uint32_t state = 0x12345678u;
  auto rng = [&]() -> std::uint32_t {
    std::uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
  };
  const std::string sigs[] = {
      "b", "y", "i", "u", "x", "t", "d", "s", "o", "g", "v", "mi", "ms",
      "ai", "as", "ax", "(is)", "(si)", "(iy)", "(ss)", "{sv}", "{iu}",
      "a{sv}", "a{iu}", "a(as)", "((si)(db))", "m(as)", "a(ms)",
  };
  for (int iteration = 0; iteration < 4000; ++iteration) {
    std::size_t len = rng() % 257;
    std::vector<std::uint8_t> data(len);
    for (std::uint8_t& byte : data) byte = static_cast<std::uint8_t>(rng());
    const std::string& sig = sigs[rng() % (sizeof(sigs) / sizeof(sigs[0]))];
    ValidationReport report = validate(ByteSpan(data), sig);
    if (report.ok) {
      // Random data validating is possible only by astronomical chance for
      // complex types; for scalar b/y it can happen.  Either way no crash.
      GV_CHECK(report.code == ErrorCode::Ok);
    }

    // The zero-copy views must also stay in bounds on garbage geometry.
    ParseResult parsed = parse_type(sig);
    if (parsed.ok) {
      Reader reader(ByteSpan(data), parsed.type);
      if (parsed.type.kind == TypeKind::Array) {
        ArrayReader array = reader.array();
        for (std::size_t i = 0; i < std::min<std::size_t>(array.size(), 8); ++i) {
          Reader child = array.at(i);
          if (child.has_type()) {
            (void)child.read_string();
            bool b = false;
            (void)child.read_bool(b);
          }
        }
      } else if (parsed.type.kind == TypeKind::Tuple ||
                 parsed.type.kind == TypeKind::DictEntry) {
        TupleReader tuple = reader.tuple();
        for (std::size_t i = 0; i < tuple.size(); ++i) {
          Reader member = tuple.at(i);
          if (member.has_type()) (void)member.read_string();
        }
      } else if (parsed.type.kind == TypeKind::Variant) {
        VariantReader variant = reader.variant();
        if (variant.ok()) (void)variant.value().read_string();
      }
    }
  }
}
