#pragma once

#include "independent_validator.hpp"
#include "test_framework.hpp"

#include "../include/cd/constrained_decoding.hpp"

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace cdtest {

struct RichFixture {
  cd::JsonSchemaPtr schema;
  cd::TokenVocab vocab;
  int eos_id = -1;
};

inline cd::JsonSchemaPtr rich_schema() {
  auto meta = cd::json_object(
      {cd::json_property("ok", cd::json_bool())}, {"ok"});
  auto payload = cd::json_object(
      {cd::json_property("value", cd::json_number()),
       cd::json_property("label", cd::json_string())},
      {"value"});
  return cd::json_object(
      {cd::json_property("name", cd::json_string()),
       cd::json_property("age", cd::json_number()),
       cd::json_property("tags", cd::json_array(cd::json_string())),
       cd::json_property("meta", meta),
       cd::json_property("payload", payload)},
      {"name", "age", "tags", "meta"}, true);
}

inline RichFixture make_rich_fixture() {
  RichFixture fixture;
  fixture.schema = rich_schema();
  fixture.eos_id = fixture.vocab.add("<|endoftext|>", true);

  auto add = [&](const std::string& token) {
    return fixture.vocab.add(token);
  };

  add("{");
  add("}");
  add("[");
  add("]");
  add(":");
  add(",");
  add(" ");
  add("\n");
  add("\t");
  add("  ");
  add(":{");
  add(": {");
  add(": [");
  add(", ");
  add(",\"");
  add("\": {\"");
  add("\": [");

  add("\"name\"");
  add("\"age\"");
  add("\"tags\"");
  add("\"meta\"");
  add("\"ok\"");
  add("\"payload\"");
  add("\"value\"");
  add("\"label\"");
  add("\"na");
  add("me\"");
  add("\"age");
  add("\"tags");
  add("\"");

  add("\"Alice\"");
  add("\"Bob\"");
  add("\"x\"");
  add("\"hello\"");
  add("\"é\"");
  add("\"😀\"");
  add("\"中\"");
  add("\"\\u00e9\"");
  add("\"\\u4e2d\"");
  add("\"\\uD83D\\uDE00\"");
  add("\"line\\nnext\"");
  add("\"tab\\t\"");
  add("\"quote\\\"\"");

  add(std::string("\xC3", 1));
  add(std::string("\xA9", 1));
  add(std::string("\xF0", 1));
  add(std::string("\x9F", 1));
  add(std::string("\x98", 1));
  add(std::string("\x80", 1));
  add(std::string("\xE4", 1));
  add(std::string("\xB8", 1));
  add(std::string("\xAD", 1));
  add(std::string("\xC3\xA9", 2));
  add(std::string("\xF0\x9F\x98\x80", 4));
  add(std::string("\xE4\xB8\xAD", 3));

  add("0");
  add("1");
  add("42");
  add("-");
  add("-1");
  add("1.5");
  add("1.");
  add("1e3");
  add("1E-2");
  add("0.0");
  add("123");
  add("01");
  add("1.2.3");

  add("true");
  add("false");
  add("null");
  add("tru");
  add("fals");
  add("nul");
  add("t");
  add("f");
  add("n");

  add("{\"name\":\"Alice\",\"age\":30,\"tags\":[\"a\",\"b\"],"
      "\"meta\":{\"ok\":true},\"payload\":{\"value\":1,\"label\":\"x\"}}");
  add("{\"name\":\"Bob\",\"age\":-1,\"tags\":[],\"meta\":{\"ok\":false}}");
  add("[1,2,3]");
  add("{\"a\":{\"b\":{\"c\":1}}}");

  add("{x}");
  add("{\"name\":}");
  add("undefined");
  add("NaN");
  add("++1");
  add(std::string("\"bad\x01\"", 6));
  add(",}");
  add("]");

  return fixture;
}

inline int find_token_id(const cd::TokenVocab& vocab, std::string_view text) {
  for (int id = 0; id < static_cast<int>(vocab.size()); ++id) {
    if (vocab[id].text == text) return id;
  }
  return -1;
}

inline cd::TokenMask brute_force_mask(const cd::TokenVocab& vocab,
                                      const cd::Config& state) {
  cd::TokenMask mask(vocab.size());
  for (int id = 0; id < static_cast<int>(vocab.size()); ++id) {
    if (vocab[id].stop) {
      if (state.accepting()) mask.set_legal(id);
      continue;
    }
    cd::Config trial = state;
    if (trial.stepText(vocab[id].text)) {
      mask.set_legal(id);
    }
  }
  return mask;
}

inline bool bitmaps_equal(const cd::TokenMask& left, const cd::TokenMask& right) {
  return left.vocab_size() == right.vocab_size() &&
         left.bitmap() == right.bitmap();
}

inline void check_mask_matches_brute_force(const cd::TokenVocab& vocab,
                                           cd::MaskCompiler& compiler,
                                           const cd::Config& state) {
  const cd::TokenMask expected = brute_force_mask(vocab, state);
  const std::shared_ptr<const cd::TokenMask> actual = compiler.compile(state);
  if (!bitmaps_equal(*actual, expected)) {
    ++cdtest::g_failures;
    std::fprintf(stderr, "MASK MISMATCH vocab=%zu mode=%d stack=%zu\n",
                vocab.size(), static_cast<int>(state.mode),
                [&] {
                  std::size_t depth = 0;
                  for (auto node = state.stack; node; node = node->below) ++depth;
                  return depth;
                }());
    for (int id = 0; id < static_cast<int>(vocab.size()); ++id) {
      if (actual->is_legal(id) != expected.is_legal(id)) {
        std::fprintf(stderr, "  id=%d expected=%d actual=%d text=", id,
                     expected.is_legal(id), actual->is_legal(id));
        for (unsigned char byte : vocab[id].text) {
          std::fprintf(stderr, "%02X ", byte);
        }
        std::fprintf(stderr, "\n");
      }
    }
  }
  ++cdtest::g_checks;
}

inline std::string make_deep_json(std::size_t depth) {
  std::string result;
  for (std::size_t i = 0; i < depth; ++i) result += "{\"a\":";
  result += "1";
  for (std::size_t i = 0; i < depth; ++i) result += "}";
  return result;
}

inline std::string make_deep_array_json(std::size_t depth) {
  std::string result;
  for (std::size_t i = 0; i < depth; ++i) result += "[";
  result += "1";
  for (std::size_t i = 0; i < depth; ++i) result += "]";
  return result;
}

}  // namespace cdtest
