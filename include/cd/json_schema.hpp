#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace cd {

enum class JsonType : unsigned char {
  Any = 0,
  Null,
  Bool,
  Number,
  String,
  Object,
  Array
};

struct JsonProperty {
  std::string name;
  std::shared_ptr<struct JsonSchema> schema;
};

struct JsonSchema {
  JsonType type = JsonType::Any;
  std::vector<JsonProperty> properties;
  std::vector<std::string> required;
  bool additional_properties = true;
  std::shared_ptr<JsonSchema> items;

  const JsonProperty* find_property(const std::string& name) const {
    for (const auto& property : properties) {
      if (property.name == name) {
        return &property;
      }
    }
    return nullptr;
  }

  bool requires_field(const std::string& name) const {
    for (const auto& required_name : required) {
      if (required_name == name) {
        return true;
      }
    }
    return false;
  }
};

using JsonSchemaPtr = std::shared_ptr<JsonSchema>;

inline JsonSchemaPtr make_schema(JsonType type = JsonType::Any) {
  auto schema = std::make_shared<JsonSchema>();
  schema->type = type;
  return schema;
}

inline JsonSchemaPtr json_any() { return make_schema(JsonType::Any); }
inline JsonSchemaPtr json_null() { return make_schema(JsonType::Null); }
inline JsonSchemaPtr json_bool() { return make_schema(JsonType::Bool); }
inline JsonSchemaPtr json_number() { return make_schema(JsonType::Number); }
inline JsonSchemaPtr json_string() { return make_schema(JsonType::String); }

inline JsonSchemaPtr json_array(JsonSchemaPtr item = json_any()) {
  auto schema = make_schema(JsonType::Array);
  schema->items = std::move(item);
  return schema;
}

inline JsonProperty json_property(std::string name, JsonSchemaPtr schema) {
  return JsonProperty{std::move(name), std::move(schema)};
}

inline JsonSchemaPtr json_object(
    std::vector<JsonProperty> properties = {},
    std::vector<std::string> required = {},
    bool additional_properties = true) {
  auto schema = make_schema(JsonType::Object);
  schema->properties = std::move(properties);
  schema->required = std::move(required);
  schema->additional_properties = additional_properties;
  return schema;
}

inline const char* json_type_name(JsonType type) {
  switch (type) {
    case JsonType::Any: return "any";
    case JsonType::Null: return "null";
    case JsonType::Bool: return "bool";
    case JsonType::Number: return "number";
    case JsonType::String: return "string";
    case JsonType::Object: return "object";
    case JsonType::Array: return "array";
  }
  return "unknown";
}

inline bool json_type_allows(JsonType expected, JsonType actual) {
  return expected == JsonType::Any || expected == actual;
}

}  // namespace cd
