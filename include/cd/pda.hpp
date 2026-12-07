#pragma once

#include "json_schema.hpp"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace cd {

inline void append_utf8(std::string& output, char32_t codepoint) {
  if (codepoint < 0x80) {
    output.push_back(static_cast<char>(codepoint));
  } else if (codepoint < 0x800) {
    output.push_back(static_cast<char>(0xC0 | (codepoint >> 6)));
    output.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
  } else if (codepoint < 0x10000) {
    output.push_back(static_cast<char>(0xE0 | (codepoint >> 12)));
    output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
    output.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
  } else {
    output.push_back(static_cast<char>(0xF0 | (codepoint >> 18)));
    output.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
    output.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
    output.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
  }
}

enum class Utf8FeedResult : unsigned char { Complete, Incomplete, Invalid };

struct Utf8Decoder {
  unsigned char remaining = 0;
  unsigned char total_length = 0;
  char32_t value = 0;

  Utf8FeedResult feed(uint8_t byte, char32_t& codepoint) {
    if (remaining == 0) {
      if (byte < 0x80) {
        codepoint = static_cast<char32_t>(byte);
        return Utf8FeedResult::Complete;
      }
      if ((byte & 0xE0) == 0xC0) {
        remaining = 1;
        total_length = 2;
        value = byte & 0x1F;
      } else if ((byte & 0xF0) == 0xE0) {
        remaining = 2;
        total_length = 3;
        value = byte & 0x0F;
      } else if ((byte & 0xF8) == 0xF0) {
        remaining = 3;
        total_length = 4;
        value = byte & 0x07;
      } else {
        return Utf8FeedResult::Invalid;
      }
      return Utf8FeedResult::Incomplete;
    }

    if ((byte & 0xC0) != 0x80) {
      return Utf8FeedResult::Invalid;
    }
    value = (value << 6) | static_cast<char32_t>(byte & 0x3F);
    --remaining;
    if (remaining != 0) {
      return Utf8FeedResult::Incomplete;
    }

    if (total_length == 2 && value < 0x80) {
      return Utf8FeedResult::Invalid;
    }
    if (total_length == 3 &&
        (value < 0x800 || (value >= 0xD800 && value <= 0xDFFF))) {
      return Utf8FeedResult::Invalid;
    }
    if (total_length == 4 && (value < 0x10000 || value > 0x10FFFF)) {
      return Utf8FeedResult::Invalid;
    }
    codepoint = value;
    return Utf8FeedResult::Complete;
  }
};

enum class Mode : uint8_t {
  RootValue,
  RootAfterValue,
  ObjectOpenKey,
  ObjectNextKey,
  ObjectColon,
  ObjectValue,
  ObjectAfterValue,
  ArrayOpenValue,
  ArrayNextValue,
  ArrayAfterValue,
  StringKey,
  StringRoot,
  StringObject,
  StringArray,
  NumberRoot,
  NumberObject,
  NumberArray,
  LiteralRoot,
  LiteralObject,
  LiteralArray
};

enum class ValueContext : uint8_t { Root, Object, Array };

enum class FrameKind : uint8_t { Object, Array };

struct Frame {
  FrameKind kind = FrameKind::Object;
  JsonSchemaPtr schema;
  std::vector<std::string> seen_keys;
  std::string current_key;
  JsonSchemaPtr value_schema;
};

struct StackNode {
  Frame frame;
  std::shared_ptr<const StackNode> below;
};

using Stack = std::shared_ptr<const StackNode>;
using ConfigHandle = std::shared_ptr<const struct Config>;

struct StringLex {
  enum class Phase : uint8_t { Body, Escape, Unicode };

  Phase phase = Phase::Body;
  std::string decoded;
  uint8_t hex_remaining = 0;
  char32_t unicode_value = 0;
  char32_t high_surrogate = 0;
};

struct NumberLex {
  enum class Phase : uint8_t {
    Start,
    Minus,
    Zero,
    IntegerDigits,
    FractionStart,
    FractionDigits,
    ExponentStart,
    ExponentSign,
    ExponentDigits
  };

  Phase phase = Phase::Start;

  bool complete() const {
    return phase == Phase::Zero || phase == Phase::IntegerDigits ||
           phase == Phase::FractionDigits || phase == Phase::ExponentDigits;
  }

  bool feed(char32_t codepoint) {
    const bool digit = codepoint >= '0' && codepoint <= '9';
    switch (phase) {
      case Phase::Start:
        if (codepoint == '-') {
          phase = Phase::Minus;
          return true;
        }
        if (codepoint == '0') {
          phase = Phase::Zero;
          return true;
        }
        if (codepoint >= '1' && codepoint <= '9') {
          phase = Phase::IntegerDigits;
          return true;
        }
        return false;
      case Phase::Minus:
        if (codepoint == '0') {
          phase = Phase::Zero;
          return true;
        }
        if (codepoint >= '1' && codepoint <= '9') {
          phase = Phase::IntegerDigits;
          return true;
        }
        return false;
      case Phase::Zero:
        if (codepoint == '.') {
          phase = Phase::FractionStart;
          return true;
        }
        if (codepoint == 'e' || codepoint == 'E') {
          phase = Phase::ExponentStart;
          return true;
        }
        return false;
      case Phase::IntegerDigits:
        if (digit) {
          return true;
        }
        if (codepoint == '.') {
          phase = Phase::FractionStart;
          return true;
        }
        if (codepoint == 'e' || codepoint == 'E') {
          phase = Phase::ExponentStart;
          return true;
        }
        return false;
      case Phase::FractionStart:
        if (digit) {
          phase = Phase::FractionDigits;
          return true;
        }
        return false;
      case Phase::FractionDigits:
        if (digit) {
          return true;
        }
        if (codepoint == 'e' || codepoint == 'E') {
          phase = Phase::ExponentStart;
          return true;
        }
        return false;
      case Phase::ExponentStart:
        if (codepoint == '+' || codepoint == '-') {
          phase = Phase::ExponentSign;
          return true;
        }
        if (digit) {
          phase = Phase::ExponentDigits;
          return true;
        }
        return false;
      case Phase::ExponentSign:
        if (digit) {
          phase = Phase::ExponentDigits;
          return true;
        }
        return false;
      case Phase::ExponentDigits:
        return digit;
    }
    return false;
  }
};

struct LiteralLex {
  enum class Kind : uint8_t { True, False, Null };

  Kind kind = Kind::True;
  uint8_t matched = 0;

  const char* spelling() const {
    switch (kind) {
      case Kind::True: return "true";
      case Kind::False: return "false";
      case Kind::Null: return "null";
    }
    return "";
  }

  size_t length() const { return std::strlen(spelling()); }

  bool feed(char32_t codepoint) {
    const char* spelling_text = spelling();
    if (matched >= length() ||
        static_cast<char32_t>(static_cast<unsigned char>(spelling_text[matched])) !=
            codepoint) {
      return false;
    }
    ++matched;
    return true;
  }

  bool complete() const { return matched == length(); }
};

struct LexState {
  StringLex string;
  NumberLex number;
  LiteralLex literal;
};

struct Config {
  Mode mode = Mode::RootValue;
  Utf8Decoder utf8;
  LexState lex;
  Stack stack;
  JsonSchemaPtr root_schema = json_any();
  std::string error;

  bool stepByte(uint8_t byte) {
    char32_t codepoint = 0;
    const Utf8FeedResult result = utf8.feed(byte, codepoint);
    if (result == Utf8FeedResult::Invalid) {
      error = "invalid UTF-8 byte sequence";
      return false;
    }
    if (result == Utf8FeedResult::Incomplete) {
      return true;
    }
    return stepCodepoint(codepoint);
  }

  bool stepText(std::string_view text) {
    for (const unsigned char byte : text) {
      if (!stepByte(static_cast<uint8_t>(byte))) {
        return false;
      }
    }
    return true;
  }

  bool accepting() const {
    if (utf8.remaining != 0) {
      return false;
    }
    if (mode == Mode::RootAfterValue && !stack) {
      return true;
    }
    if (mode == Mode::NumberRoot && lex.number.complete() &&
        json_type_allows(root_schema ? root_schema->type : JsonType::Any,
                          JsonType::Number)) {
      return true;
    }
    if (mode == Mode::LiteralRoot && lex.literal.complete()) {
      const JsonType actual = lex.literal.kind == LiteralLex::Kind::Null
                                  ? JsonType::Null
                                  : JsonType::Bool;
      return json_type_allows(root_schema ? root_schema->type : JsonType::Any,
                              actual);
    }
    return false;
  }

  void push_frame(Frame frame) {
    stack = std::make_shared<StackNode>(StackNode{std::move(frame), stack});
  }

  void pop_frame() {
    if (stack) {
      stack = stack->below;
    }
  }

  void replace_top_frame(Frame frame) {
    stack = std::make_shared<StackNode>(
        StackNode{std::move(frame), stack ? stack->below : nullptr});
  }

  bool stepCodepoint(char32_t codepoint) {
    if (is_json_whitespace(codepoint) && !is_lexical_mode(mode)) {
      return true;
    }

    switch (mode) {
      case Mode::RootValue:
        return start_value(codepoint);
      case Mode::RootAfterValue:
        return fail("unexpected content after complete JSON document");
      case Mode::ObjectOpenKey:
        if (codepoint == '"') {
          begin_key_string();
          return true;
        }
        if (codepoint == '}') {
          return close_container();
        }
        return fail("expected object key or '}'");
      case Mode::ObjectNextKey:
        if (codepoint == '"') {
          begin_key_string();
          return true;
        }
        if (codepoint == '}') {
          return fail("trailing comma before object closing brace");
        }
        return fail("expected object key after comma");
      case Mode::ObjectColon:
        if (codepoint == ':') {
          mode = Mode::ObjectValue;
          return true;
        }
        return fail("expected ':' after object key");
      case Mode::ObjectValue:
        return start_value(codepoint);
      case Mode::ObjectAfterValue:
        if (codepoint == ',') {
          mode = Mode::ObjectNextKey;
          return true;
        }
        if (codepoint == '}') {
          return close_container();
        }
        return fail("expected ',' or '}' after object value");
      case Mode::ArrayOpenValue:
        if (codepoint == ']') {
          return close_container();
        }
        return start_value(codepoint);
      case Mode::ArrayNextValue:
        if (codepoint == ']') {
          return fail("trailing comma before array closing bracket");
        }
        return start_value(codepoint);
      case Mode::ArrayAfterValue:
        if (codepoint == ',') {
          mode = Mode::ArrayNextValue;
          return true;
        }
        if (codepoint == ']') {
          return close_container();
        }
        return fail("expected ',' or ']' after array value");
      case Mode::StringKey:
        return feed_string(codepoint);
      case Mode::StringRoot:
      case Mode::StringObject:
      case Mode::StringArray:
        return feed_string(codepoint);
      case Mode::NumberRoot:
      case Mode::NumberObject:
      case Mode::NumberArray:
        return feed_number(codepoint);
      case Mode::LiteralRoot:
      case Mode::LiteralObject:
      case Mode::LiteralArray:
        return feed_literal(codepoint);
    }
    return fail("unknown parser mode");
  }

 private:
  bool fail(std::string message) {
    error = std::move(message);
    return false;
  }

  static bool is_json_whitespace(char32_t codepoint) {
    return codepoint == ' ' || codepoint == '\t' || codepoint == '\n' ||
           codepoint == '\r';
  }

  static bool is_lexical_mode(Mode mode) {
    return mode == Mode::StringKey || mode == Mode::StringRoot ||
           mode == Mode::StringObject || mode == Mode::StringArray ||
           mode == Mode::NumberRoot || mode == Mode::NumberObject ||
           mode == Mode::NumberArray || mode == Mode::LiteralRoot ||
           mode == Mode::LiteralObject || mode == Mode::LiteralArray;
  }

  static ValueContext context_for_mode(Mode mode) {
    switch (mode) {
      case Mode::RootValue:
      case Mode::StringRoot:
      case Mode::NumberRoot:
      case Mode::LiteralRoot:
        return ValueContext::Root;
      case Mode::ObjectValue:
      case Mode::StringObject:
      case Mode::NumberObject:
      case Mode::LiteralObject:
        return ValueContext::Object;
      case Mode::ArrayOpenValue:
      case Mode::ArrayNextValue:
      case Mode::StringArray:
      case Mode::NumberArray:
      case Mode::LiteralArray:
        return ValueContext::Array;
      default:
        return ValueContext::Root;
    }
  }

  static Mode string_mode_for_context(ValueContext context) {
    switch (context) {
      case ValueContext::Root: return Mode::StringRoot;
      case ValueContext::Object: return Mode::StringObject;
      case ValueContext::Array: return Mode::StringArray;
    }
    return Mode::StringRoot;
  }

  static Mode number_mode_for_context(ValueContext context) {
    switch (context) {
      case ValueContext::Root: return Mode::NumberRoot;
      case ValueContext::Object: return Mode::NumberObject;
      case ValueContext::Array: return Mode::NumberArray;
    }
    return Mode::NumberRoot;
  }

  static Mode literal_mode_for_context(ValueContext context) {
    switch (context) {
      case ValueContext::Root: return Mode::LiteralRoot;
      case ValueContext::Object: return Mode::LiteralObject;
      case ValueContext::Array: return Mode::LiteralArray;
    }
    return Mode::LiteralRoot;
  }

  static Mode after_value_mode(ValueContext context) {
    switch (context) {
      case ValueContext::Root: return Mode::RootAfterValue;
      case ValueContext::Object: return Mode::ObjectAfterValue;
      case ValueContext::Array: return Mode::ArrayAfterValue;
    }
    return Mode::RootAfterValue;
  }

  JsonSchemaPtr expected_schema(ValueContext context) const {
    if (context == ValueContext::Root) {
      return root_schema;
    }
    if (!stack) {
      return nullptr;
    }
    if (context == ValueContext::Object) {
      return stack->frame.value_schema;
    }
    return stack->frame.schema ? stack->frame.schema->items : nullptr;
  }

  bool schema_allows(ValueContext context, JsonType actual) const {
    const JsonSchemaPtr schema = expected_schema(context);
    return json_type_allows(schema ? schema->type : JsonType::Any, actual);
  }

  bool start_value(char32_t codepoint) {
    const ValueContext context = context_for_mode(mode);
    const JsonSchemaPtr schema = expected_schema(context);
    const JsonType expected_type =
        schema ? schema->type : JsonType::Any;

    if (codepoint == '{') {
      if (!json_type_allows(expected_type, JsonType::Object)) {
        return fail("schema does not allow object");
      }
      Frame frame;
      frame.kind = FrameKind::Object;
      frame.schema = schema;
      push_frame(std::move(frame));
      mode = Mode::ObjectOpenKey;
      return true;
    }
    if (codepoint == '[') {
      if (!json_type_allows(expected_type, JsonType::Array)) {
        return fail("schema does not allow array");
      }
      Frame frame;
      frame.kind = FrameKind::Array;
      frame.schema = schema;
      push_frame(std::move(frame));
      mode = Mode::ArrayOpenValue;
      return true;
    }
    if (codepoint == '"') {
      if (!json_type_allows(expected_type, JsonType::String)) {
        return fail("schema does not allow string");
      }
      lex.string = StringLex{};
      mode = string_mode_for_context(context);
      return true;
    }
    if (codepoint == 't' || codepoint == 'f') {
      if (!json_type_allows(expected_type, JsonType::Bool)) {
        return fail("schema does not allow boolean");
      }
      lex.literal = LiteralLex{};
      lex.literal.kind = codepoint == 't' ? LiteralLex::Kind::True
                                          : LiteralLex::Kind::False;
      mode = literal_mode_for_context(context);
      return lex.literal.feed(codepoint);
    }
    if (codepoint == 'n') {
      if (!json_type_allows(expected_type, JsonType::Null)) {
        return fail("schema does not allow null");
      }
      lex.literal = LiteralLex{};
      lex.literal.kind = LiteralLex::Kind::Null;
      mode = literal_mode_for_context(context);
      return lex.literal.feed(codepoint);
    }
    if (codepoint == '-' || (codepoint >= '0' && codepoint <= '9')) {
      if (!json_type_allows(expected_type, JsonType::Number)) {
        return fail("schema does not allow number");
      }
      lex.number = NumberLex{};
      mode = number_mode_for_context(context);
      return lex.number.feed(codepoint);
    }
    return fail("unexpected JSON value start");
  }

  void begin_key_string() {
    lex.string = StringLex{};
    mode = Mode::StringKey;
  }

  static int hex_value(char32_t codepoint) {
    if (codepoint >= '0' && codepoint <= '9') return codepoint - '0';
    if (codepoint >= 'a' && codepoint <= 'f') return codepoint - 'a' + 10;
    if (codepoint >= 'A' && codepoint <= 'F') return codepoint - 'A' + 10;
    return -1;
  }

  bool feed_string(char32_t codepoint) {
    StringLex& string_lex = lex.string;

    if (string_lex.phase == StringLex::Phase::Body) {
      if (codepoint == '"') {
        if (string_lex.high_surrogate != 0) {
          return fail("unterminated surrogate pair in string escape");
        }
        if (mode == Mode::StringKey) {
          return complete_key();
        }
        const ValueContext context = context_for_mode(mode);
        if (!schema_allows(context, JsonType::String)) {
          return fail("schema does not allow string");
        }
        lex.string = StringLex{};
        mode = after_value_mode(context);
        return true;
      }
      if (codepoint == '\\') {
        string_lex.phase = StringLex::Phase::Escape;
        return true;
      }
      if (codepoint < 0x20) {
        return fail("unescaped control character in string");
      }
      append_utf8(string_lex.decoded, codepoint);
      return true;
    }

    if (string_lex.phase == StringLex::Phase::Escape) {
      char32_t decoded = 0;
      switch (codepoint) {
        case '"': decoded = '"'; break;
        case '\\': decoded = '\\'; break;
        case '/': decoded = '/'; break;
        case 'b': decoded = U'\b'; break;
        case 'f': decoded = U'\f'; break;
        case 'n': decoded = U'\n'; break;
        case 'r': decoded = U'\r'; break;
        case 't': decoded = U'\t'; break;
        case 'u':
          string_lex.phase = StringLex::Phase::Unicode;
          string_lex.hex_remaining = 4;
          string_lex.unicode_value = 0;
          return true;
        default:
          return fail("invalid string escape");
      }
      append_utf8(string_lex.decoded, decoded);
      string_lex.phase = StringLex::Phase::Body;
      return true;
    }

    const int digit = hex_value(codepoint);
    if (digit < 0) {
      return fail("invalid Unicode escape hexadecimal digit");
    }
    string_lex.unicode_value = (string_lex.unicode_value << 4) |
                               static_cast<char32_t>(digit);
    --string_lex.hex_remaining;
    if (string_lex.hex_remaining != 0) {
      return true;
    }

    const char32_t escaped = string_lex.unicode_value;
    if (string_lex.high_surrogate != 0) {
      if (escaped < 0xDC00 || escaped > 0xDFFF) {
        return fail("expected low surrogate after high surrogate");
      }
      const char32_t combined =
          0x10000 + ((string_lex.high_surrogate - 0xD800) << 10) +
          (escaped - 0xDC00);
      append_utf8(string_lex.decoded, combined);
      string_lex.high_surrogate = 0;
    } else if (escaped >= 0xD800 && escaped <= 0xDBFF) {
      string_lex.high_surrogate = escaped;
    } else if (escaped >= 0xDC00 && escaped <= 0xDFFF) {
      return fail("lone low surrogate in Unicode escape");
    } else {
      append_utf8(string_lex.decoded, escaped);
    }

    string_lex.phase = StringLex::Phase::Body;
    string_lex.unicode_value = 0;
    return true;
  }

  bool complete_key() {
    if (!stack || stack->frame.kind != FrameKind::Object) {
      return fail("object key outside object frame");
    }

    Frame frame = stack->frame;
    const std::string key = std::move(lex.string.decoded);
    lex.string = StringLex{};

    for (const auto& existing : frame.seen_keys) {
      if (existing == key) {
        return fail("duplicate object key");
      }
    }

    const JsonProperty* property =
        frame.schema ? frame.schema->find_property(key) : nullptr;
    if (frame.schema && !frame.schema->additional_properties &&
        property == nullptr) {
      return fail("unknown object property for schema");
    }

    frame.seen_keys.push_back(key);
    frame.current_key = key;
    frame.value_schema = property ? property->schema : nullptr;
    replace_top_frame(std::move(frame));
    mode = Mode::ObjectColon;
    return true;
  }

  bool feed_number(char32_t codepoint) {
    const ValueContext context = context_for_mode(mode);
    if (is_json_whitespace(codepoint) || codepoint == ',' ||
        codepoint == '}' || codepoint == ']') {
      if (!lex.number.complete()) {
        return fail("incomplete JSON number");
      }
      if (!schema_allows(context, JsonType::Number)) {
        return fail("schema does not allow number");
      }
      lex.number = NumberLex{};
      mode = after_value_mode(context);
      return stepCodepoint(codepoint);
    }
    if (!lex.number.feed(codepoint)) {
      return fail("invalid JSON number syntax");
    }
    return true;
  }

  bool feed_literal(char32_t codepoint) {
    if (!lex.literal.feed(codepoint)) {
      return fail("invalid JSON literal");
    }
    if (!lex.literal.complete()) {
      return true;
    }

    const ValueContext context = context_for_mode(mode);
    const JsonType actual = lex.literal.kind == LiteralLex::Kind::Null
                                ? JsonType::Null
                                : JsonType::Bool;
    if (!schema_allows(context, actual)) {
      return fail("schema does not allow literal");
    }
    lex.literal = LiteralLex{};
    mode = after_value_mode(context);
    return true;
  }

  bool close_container() {
    if (!stack) {
      return fail("unexpected container closing delimiter");
    }
    const Frame& closing = stack->frame;
    if (closing.kind == FrameKind::Object && closing.schema) {
      for (const std::string& required : closing.schema->required) {
        bool present = false;
        for (const std::string& seen : closing.seen_keys) {
          if (seen == required) {
            present = true;
            break;
          }
        }
        if (!present) {
          return fail("missing required object field: " + required);
        }
      }
    }

    pop_frame();
    if (!stack) {
      mode = Mode::RootAfterValue;
    } else {
      mode = stack->frame.kind == FrameKind::Object
                 ? Mode::ObjectAfterValue
                 : Mode::ArrayAfterValue;
    }
    return true;
  }
};

inline bool config_equal(const Config& left, const Config& right) {
  if (left.mode != right.mode || left.utf8.remaining != right.utf8.remaining ||
      left.utf8.total_length != right.utf8.total_length ||
      left.utf8.value != right.utf8.value ||
      left.root_schema.get() != right.root_schema.get()) {
    return false;
  }

  const StringLex& ls = left.lex.string;
  const StringLex& rs = right.lex.string;
  if (ls.phase != rs.phase || ls.decoded != rs.decoded ||
      ls.hex_remaining != rs.hex_remaining ||
      ls.unicode_value != rs.unicode_value ||
      ls.high_surrogate != rs.high_surrogate) {
    return false;
  }
  if (left.lex.number.phase != right.lex.number.phase ||
      left.lex.literal.kind != right.lex.literal.kind ||
      left.lex.literal.matched != right.lex.literal.matched) {
    return false;
  }

  const StackNode* ln = left.stack.get();
  const StackNode* rn = right.stack.get();
  while (ln != nullptr || rn != nullptr) {
    if (ln == nullptr || rn == nullptr) return false;
    const Frame& lf = ln->frame;
    const Frame& rf = rn->frame;
    if (lf.kind != rf.kind || lf.schema.get() != rf.schema.get() ||
        lf.seen_keys != rf.seen_keys || lf.current_key != rf.current_key ||
        lf.value_schema.get() != rf.value_schema.get()) {
      return false;
    }
    ln = ln->below.get();
    rn = rn->below.get();
  }
  return true;
}

inline std::size_t hash_combine(std::size_t seed, std::size_t value) {
  return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

inline std::size_t hash_config(const Config& config) {
  std::size_t hash_value = std::hash<int>{}(static_cast<int>(config.mode));
  hash_value = hash_combine(hash_value, config.utf8.remaining);
  hash_value = hash_combine(hash_value, config.utf8.total_length);
  hash_value = hash_combine(hash_value, static_cast<std::size_t>(config.utf8.value));
  hash_value = hash_combine(
      hash_value, reinterpret_cast<std::uintptr_t>(config.root_schema.get()));

  const StringLex& string_lex = config.lex.string;
  hash_value = hash_combine(hash_value, static_cast<int>(string_lex.phase));
  hash_value = hash_combine(hash_value, std::hash<std::string>{}(string_lex.decoded));
  hash_value = hash_combine(hash_value, string_lex.hex_remaining);
  hash_value = hash_combine(hash_value,
                            static_cast<std::size_t>(string_lex.unicode_value));
  hash_value = hash_combine(hash_value,
                            static_cast<std::size_t>(string_lex.high_surrogate));
  hash_value = hash_combine(hash_value,
                            static_cast<int>(config.lex.number.phase));
  hash_value = hash_combine(hash_value,
                            static_cast<int>(config.lex.literal.kind));
  hash_value = hash_combine(hash_value, config.lex.literal.matched);

  for (const StackNode* node = config.stack.get(); node != nullptr;
       node = node->below.get()) {
    const Frame& frame = node->frame;
    hash_value = hash_combine(hash_value, static_cast<int>(frame.kind));
    hash_value = hash_combine(
        hash_value, reinterpret_cast<std::uintptr_t>(frame.schema.get()));
    hash_value = hash_combine(
        hash_value, std::hash<std::string>{}(frame.current_key));
    hash_value = hash_combine(
        hash_value, reinterpret_cast<std::uintptr_t>(frame.value_schema.get()));
    for (const std::string& key : frame.seen_keys) {
      hash_value = hash_combine(hash_value, std::hash<std::string>{}(key));
    }
  }
  return hash_value;
}

inline bool operator==(const Config& left, const Config& right) {
  return config_equal(left, right);
}

class PdaEngine {
 public:
  explicit PdaEngine(JsonSchemaPtr root_schema = json_any()) {
    auto initial = std::make_shared<Config>();
    initial->root_schema = std::move(root_schema);
    state_ = std::move(initial);
  }

  const Config& state() const { return *state_; }
  ConfigHandle snapshot() const { return state_; }
  void restore(ConfigHandle snapshot) { state_ = std::move(snapshot); }

  bool consumeByte(uint8_t byte) {
    auto next = std::make_shared<Config>(*state_);
    if (!next->stepByte(byte)) {
      last_error_ = next->error;
      return false;
    }
    state_ = std::move(next);
    return true;
  }

  bool consumeText(std::string_view text) {
    auto next = std::make_shared<Config>(*state_);
    if (!next->stepText(text)) {
      last_error_ = next->error;
      return false;
    }
    state_ = std::move(next);
    return true;
  }

  const std::string& last_error() const { return last_error_; }

 private:
  ConfigHandle state_;
  std::string last_error_;
};

}  // namespace cd

namespace std {

template <>
struct hash<cd::Config> {
  std::size_t operator()(const cd::Config& config) const noexcept {
    return cd::hash_config(config);
  }
};

}  // namespace std
