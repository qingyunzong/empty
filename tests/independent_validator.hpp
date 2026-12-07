#pragma once

#include "../include/cd/json_schema.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace cdtest {

struct IndependentJsonValue {
  enum class Type { Null, Bool, Number, String, Array, Object };

  Type type = Type::Null;
  bool boolean = false;
  std::string number;
  std::string string;
  std::vector<IndependentJsonValue> array;
  std::vector<std::pair<std::string, IndependentJsonValue>> object;
};

class IndependentJsonParser {
 public:
  struct ParseError {};

  explicit IndependentJsonParser(std::string_view input) : input_(input) {}

  bool parse(IndependentJsonValue& result, std::string& error) {
    skip_whitespace();
    if (!parse_value(result, error)) return false;
    skip_whitespace();
    if (position_ != input_.size()) {
      error = "trailing JSON data";
      return false;
    }
    return true;
  }

 private:
  std::string_view input_;
  std::size_t position_ = 0;

  [[noreturn]] static void fail(std::string& error, const std::string& message) {
    error = message;
    throw ParseError();
  }

  bool consume_literal(const char* literal, std::string& error) {
    const std::size_t length = std::char_traits<char>::length(literal);
    if (input_.compare(position_, length, literal) != 0) {
      fail(error, std::string("expected literal ") + literal);
    }
    position_ += length;
    return true;
  }

  void skip_whitespace() {
    while (position_ < input_.size()) {
      const char c = input_[position_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++position_;
      } else {
        break;
      }
    }
  }

  static void append_utf8(std::string& output, char32_t cp) {
    if (cp < 0x80) {
      output.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      output.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      output.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      output.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      output.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      output.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      output.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      output.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      output.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      output.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }

  int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  }

  bool parse_string(std::string& output, std::string& error) {
    if (position_ >= input_.size() || input_[position_] != '"') {
      fail(error, "expected opening string quote");
    }
    ++position_;
    char32_t high_surrogate = 0;

    while (position_ < input_.size()) {
      const unsigned char byte = static_cast<unsigned char>(input_[position_]);
      if (byte == '"') {
        if (high_surrogate != 0) fail(error, "unterminated surrogate pair");
        ++position_;
        return true;
      }
      if (byte < 0x20) fail(error, "unescaped control character");

      if (byte == '\\') {
        ++position_;
        if (position_ >= input_.size()) fail(error, "truncated escape");
        const char escape = input_[position_++];
        switch (escape) {
          case '"': output.push_back('"'); break;
          case '\\': output.push_back('\\'); break;
          case '/': output.push_back('/'); break;
          case 'b': output.push_back('\b'); break;
          case 'f': output.push_back('\f'); break;
          case 'n': output.push_back('\n'); break;
          case 'r': output.push_back('\r'); break;
          case 't': output.push_back('\t'); break;
          case 'u': {
            char32_t value = 0;
            for (int i = 0; i < 4; ++i) {
              if (position_ >= input_.size()) fail(error, "truncated unicode escape");
              const int digit = hex_digit(input_[position_++]);
              if (digit < 0) fail(error, "invalid unicode hex digit");
              value = (value << 4) | static_cast<char32_t>(digit);
            }
            if (high_surrogate != 0) {
              if (value < 0xDC00 || value > 0xDFFF) {
                fail(error, "expected low surrogate");
              }
              append_utf8(output, 0x10000 +
                                      ((high_surrogate - 0xD800) << 10) +
                                      (value - 0xDC00));
              high_surrogate = 0;
            } else if (value >= 0xD800 && value <= 0xDBFF) {
              high_surrogate = value;
            } else if (value >= 0xDC00 && value <= 0xDFFF) {
              fail(error, "lone low surrogate");
            } else {
              append_utf8(output, value);
            }
            break;
          }
          default: fail(error, "invalid string escape");
        }
        continue;
      }

      char32_t codepoint = 0;
      int extra = 0;
      if (byte < 0x80) {
        codepoint = byte;
      } else if ((byte & 0xE0) == 0xC0) {
        codepoint = byte & 0x1F;
        extra = 1;
      } else if ((byte & 0xF0) == 0xE0) {
        codepoint = byte & 0x0F;
        extra = 2;
      } else if ((byte & 0xF8) == 0xF0) {
        codepoint = byte & 0x07;
        extra = 3;
      } else {
        fail(error, "invalid UTF-8 leading byte");
      }

      for (int i = 0; i < extra; ++i) {
        if (position_ + 1 >= input_.size()) fail(error, "truncated UTF-8");
        const unsigned char continuation =
            static_cast<unsigned char>(input_[position_ + 1]);
        if ((continuation & 0xC0) != 0x80) fail(error, "invalid UTF-8 continuation");
        codepoint = (codepoint << 6) | (continuation & 0x3F);
        ++position_;
      }
      if (extra == 1 && codepoint < 0x80) fail(error, "overlong UTF-8");
      if (extra == 2 && (codepoint < 0x800 ||
                        (codepoint >= 0xD800 && codepoint <= 0xDFFF))) {
        fail(error, "invalid UTF-8 codepoint");
      }
      if (extra == 3 && (codepoint < 0x10000 || codepoint > 0x10FFFF)) {
        fail(error, "invalid UTF-8 codepoint");
      }
      append_utf8(output, codepoint);
      ++position_;
    }
    fail(error, "unterminated string");
  }

  bool parse_number(IndependentJsonValue& result, std::string& error) {
    const std::size_t start = position_;
    if (position_ < input_.size() && input_[position_] == '-') ++position_;
    if (position_ >= input_.size()) fail(error, "invalid number");
    if (input_[position_] == '0') {
      ++position_;
    } else if (input_[position_] >= '1' && input_[position_] <= '9') {
      while (position_ < input_.size() && input_[position_] >= '0' &&
             input_[position_] <= '9') {
        ++position_;
      }
    } else {
      fail(error, "invalid number integer part");
    }

    if (position_ < input_.size() && input_[position_] == '.') {
      ++position_;
      if (position_ >= input_.size() || input_[position_] < '0' ||
          input_[position_] > '9') {
        fail(error, "invalid number fraction");
      }
      while (position_ < input_.size() && input_[position_] >= '0' &&
             input_[position_] <= '9') {
        ++position_;
      }
    }

    if (position_ < input_.size() &&
        (input_[position_] == 'e' || input_[position_] == 'E')) {
      ++position_;
      if (position_ < input_.size() &&
          (input_[position_] == '+' || input_[position_] == '-')) {
        ++position_;
      }
      if (position_ >= input_.size() || input_[position_] < '0' ||
          input_[position_] > '9') {
        fail(error, "invalid number exponent");
      }
      while (position_ < input_.size() && input_[position_] >= '0' &&
             input_[position_] <= '9') {
        ++position_;
      }
    }

    result.type = IndependentJsonValue::Type::Number;
    result.number.assign(input_.data() + start, position_ - start);
    return true;
  }

  bool parse_array(IndependentJsonValue& result, std::string& error) {
    ++position_;
    result.type = IndependentJsonValue::Type::Array;
    skip_whitespace();
    if (position_ < input_.size() && input_[position_] == ']') {
      ++position_;
      return true;
    }

    while (true) {
      IndependentJsonValue value;
      if (!parse_value(value, error)) return false;
      result.array.push_back(std::move(value));
      skip_whitespace();
      if (position_ >= input_.size()) fail(error, "unterminated array");
      if (input_[position_] == ',') {
        ++position_;
        skip_whitespace();
        if (position_ < input_.size() && input_[position_] == ']') {
          fail(error, "trailing comma in array");
        }
        continue;
      }
      if (input_[position_] == ']') {
        ++position_;
        return true;
      }
      fail(error, "expected ',' or ']' in array");
    }
  }

  bool parse_object(IndependentJsonValue& result, std::string& error) {
    ++position_;
    result.type = IndependentJsonValue::Type::Object;
    skip_whitespace();
    if (position_ < input_.size() && input_[position_] == '}') {
      ++position_;
      return true;
    }

    while (true) {
      skip_whitespace();
      if (position_ >= input_.size() || input_[position_] != '"') {
        fail(error, "expected object key string");
      }
      std::string key;
      if (!parse_string(key, error)) return false;
      for (const auto& entry : result.object) {
        if (entry.first == key) fail(error, "duplicate object key: " + key);
      }

      skip_whitespace();
      if (position_ >= input_.size() || input_[position_] != ':') {
        fail(error, "expected ':' after object key");
      }
      ++position_;
      skip_whitespace();

      IndependentJsonValue value;
      if (!parse_value(value, error)) return false;
      result.object.emplace_back(std::move(key), std::move(value));

      skip_whitespace();
      if (position_ >= input_.size()) fail(error, "unterminated object");
      if (input_[position_] == ',') {
        ++position_;
        continue;
      }
      if (input_[position_] == '}') {
        ++position_;
        return true;
      }
      fail(error, "expected ',' or '}' in object");
    }
  }

  bool parse_value(IndependentJsonValue& result, std::string& error) {
    skip_whitespace();
    if (position_ >= input_.size()) fail(error, "unexpected end of JSON");
    const char c = input_[position_];
    if (c == '"') {
      result.type = IndependentJsonValue::Type::String;
      return parse_string(result.string, error);
    }
    if (c == '{') return parse_object(result, error);
    if (c == '[') return parse_array(result, error);
    if (c == 't') {
      consume_literal("true", error);
      result.type = IndependentJsonValue::Type::Bool;
      result.boolean = true;
      return true;
    }
    if (c == 'f') {
      consume_literal("false", error);
      result.type = IndependentJsonValue::Type::Bool;
      result.boolean = false;
      return true;
    }
    if (c == 'n') {
      consume_literal("null", error);
      result.type = IndependentJsonValue::Type::Null;
      return true;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      return parse_number(result, error);
    }
    fail(error, "unexpected JSON token");
  }
};

struct IndependentSchema {
  enum class Type { Any, Null, Bool, Number, String, Object, Array };

  Type type = Type::Any;
  std::vector<std::pair<std::string, IndependentSchema>> properties;
  std::vector<std::string> required;
  bool additional_properties = true;
  std::shared_ptr<IndependentSchema> items;
};

inline IndependentSchema convert_schema(const cd::JsonSchema& schema) {
  IndependentSchema result;
  result.type = static_cast<IndependentSchema::Type>(schema.type);
  result.required = schema.required;
  result.additional_properties = schema.additional_properties;
  for (const cd::JsonProperty& property : schema.properties) {
    result.properties.emplace_back(property.name, convert_schema(*property.schema));
  }
  if (schema.items) {
    result.items = std::make_shared<IndependentSchema>(convert_schema(*schema.items));
  }
  return result;
}

inline bool validate_independent_schema(const IndependentJsonValue& value,
                                       const IndependentSchema& schema,
                                       std::string& error) {
  switch (schema.type) {
    case IndependentSchema::Type::Any:
      break;
    case IndependentSchema::Type::Null:
      if (value.type != IndependentJsonValue::Type::Null) {
        error = "expected null";
        return false;
      }
      break;
    case IndependentSchema::Type::Bool:
      if (value.type != IndependentJsonValue::Type::Bool) {
        error = "expected bool";
        return false;
      }
      break;
    case IndependentSchema::Type::Number:
      if (value.type != IndependentJsonValue::Type::Number) {
        error = "expected number";
        return false;
      }
      break;
    case IndependentSchema::Type::String:
      if (value.type != IndependentJsonValue::Type::String) {
        error = "expected string";
        return false;
      }
      break;
    case IndependentSchema::Type::Object:
      if (value.type != IndependentJsonValue::Type::Object) {
        error = "expected object";
        return false;
      }
      for (const std::string& required : schema.required) {
        bool found = false;
        for (const auto& entry : value.object) {
          if (entry.first == required) {
            found = true;
            break;
          }
        }
        if (!found) {
          error = "missing required field: " + required;
          return false;
        }
      }
      for (const auto& entry : value.object) {
        const IndependentSchema* property_schema = nullptr;
        for (const auto& property : schema.properties) {
          if (property.first == entry.first) {
            property_schema = &property.second;
            break;
          }
        }
        if (!property_schema) {
          if (!schema.additional_properties) {
            error = "unexpected property: " + entry.first;
            return false;
          }
          continue;
        }
        if (!validate_independent_schema(entry.second, *property_schema, error)) {
          return false;
        }
      }
      break;
    case IndependentSchema::Type::Array:
      if (value.type != IndependentJsonValue::Type::Array) {
        error = "expected array";
        return false;
      }
      if (schema.items) {
        for (const IndependentJsonValue& item : value.array) {
          if (!validate_independent_schema(item, *schema.items, error)) {
            return false;
          }
        }
      }
      break;
  }
  return true;
}

inline bool independent_validate(std::string_view text,
                                 const cd::JsonSchema& schema,
                                 std::string& error) {
  IndependentJsonParser parser(text);
  IndependentJsonValue value;
  try {
    if (!parser.parse(value, error)) return false;
  } catch (const IndependentJsonParser::ParseError&) {
    if (error.empty()) error = "strict JSON parse error";
    return false;
  }
  const IndependentSchema independent_schema = convert_schema(schema);
  return validate_independent_schema(value, independent_schema, error);
}

}  // namespace cdtest
