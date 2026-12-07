#include "test_support.hpp"

using namespace cd;

namespace {

void expect_rejected(const JsonSchemaPtr& schema, const std::string& document,
                     const char* label) {
  Config config;
  config.root_schema = schema;
  const bool consumed_all = config.stepText(document);
  const bool incorrectly_accepted = consumed_all && config.accepting();
  CD_CHECK(!incorrectly_accepted);

  std::string validator_error;
  CD_CHECK(!cdtest::independent_validate(document, *schema, validator_error));
  if (incorrectly_accepted) {
    std::fprintf(stderr, "expected rejection: %s\n", label);
  }
}

}  // namespace

void run_pda_tests() {
  const JsonSchemaPtr schema = cdtest::rich_schema();

  {
    const std::string document =
        "{\"name\":\"Alice\",\"age\":30,\"tags\":[\"a\",\"b\"],"
        "\"meta\":{\"ok\":true},\"payload\":{\"value\":1,\"label\":\"x\"}}";
    PdaEngine engine(schema);
    CD_CHECK(engine.consumeText(document));
    CD_CHECK(engine.state().accepting());

    std::string error;
    CD_CHECK(cdtest::independent_validate(document, *schema, error));
  }

  {
    const std::string document =
        "{\"name\":\"é😀中\",\"age\":42,\"tags\":[\"β\",\"😀\"],"
        "\"meta\":{\"ok\":false}}";
    PdaEngine engine(schema);
    for (const unsigned char byte : document) {
      CD_CHECK(engine.consumeByte(static_cast<uint8_t>(byte)));
    }
    CD_CHECK(engine.state().accepting());

    std::string error;
    CD_CHECK(cdtest::independent_validate(document, *schema, error));
  }

  {
    PdaEngine engine(schema);
    const std::vector<std::string> fragments = {
        "{\"name\":\"",
        std::string("\xC3", 1), std::string("\xA9", 1),
        std::string("\xF0\x9F\x98\x80", 4),
        std::string("\xE4\xB8\xAD", 3),
        "\",\"age\":1,\"tags\":[],\"meta\":{\"ok\":false}}"};
    for (const std::string& fragment : fragments) {
      CD_CHECK(engine.consumeText(fragment));
    }
    CD_CHECK(engine.state().accepting());
  }

  {
    auto payload_schema = json_object(
        {json_property("value", json_number())}, {"value"});
    auto payload_root_schema =
        json_object({json_property("payload", payload_schema)}, {});
    PdaEngine engine(payload_root_schema);
    CD_CHECK(engine.consumeText("{\"payload\""));
    CD_CHECK(engine.state().mode == Mode::ObjectColon);
    CD_CHECK(engine.consumeText(": {"));
    CD_CHECK(engine.state().mode == Mode::ObjectOpenKey);
    CD_CHECK(engine.consumeText("\"value\": 7}"));
    CD_CHECK(engine.consumeText("}"));
    CD_CHECK(engine.state().accepting());
  }

  {
    const JsonSchemaPtr strict_object = json_object(
        {json_property("name", json_string())}, {"name"}, false);

    expect_rejected(schema, "{\"name\":\"Alice\"}", "missing required fields");
    expect_rejected(strict_object,
                    "{\"name\":\"Alice\",\"unexpected\":1}",
                    "additional property");
    expect_rejected(strict_object,
                    "{\"name\":\"Alice\",\"name\":\"Bob\"}",
                    "duplicate key");
    expect_rejected(strict_object, "{\"name\":\"Alice,}", "truncated/typo");
    expect_rejected(strict_object, "{\"name\":\"Alice\",}", "trailing comma");
    expect_rejected(schema, "{\"name\":1,\"age\":1,\"tags\":[],"
                            "\"meta\":{\"ok\":true}}",
                    "wrong string type");
    expect_rejected(schema, "{\"name\":\"Alice\",\"age\":1,\"tags\":[],"
                            "\"meta\":{}}",
                    "missing nested required");
    expect_rejected(json_any(), "{\"value\":01}", "leading zero number");
    expect_rejected(json_any(), "{\"value\":1.}", "incomplete fraction");
    expect_rejected(json_any(), "{\"value\":1e}", "incomplete exponent");
    expect_rejected(json_any(), "{\"name\":\"bad\\x\"}", "bad escape");
    expect_rejected(json_any(),
                    std::string("{\"name\":\"a\x01b\"}"),
                    "raw control character");
    expect_rejected(json_any(), "{\"name\":\"\\uD800\"}", "lone high surrogate");
    expect_rejected(json_any(),
                    std::string("{\"name\":\"\xFF\"}"),
                    "invalid UTF-8");
    expect_rejected(json_any(), "{\"a\":1}x", "trailing data");
  }

  for (const std::size_t depth : {std::size_t{1}, std::size_t{16},
                                   std::size_t{128}, std::size_t{512}}) {
    const std::string deep_object = cdtest::make_deep_json(depth);
    PdaEngine engine(json_any());
    CD_CHECK(engine.consumeText(deep_object));
    CD_CHECK(engine.state().accepting());

    std::string error;
    CD_CHECK(cdtest::independent_validate(deep_object, *json_any(), error));

    const std::string deep_array = cdtest::make_deep_array_json(depth);
    PdaEngine array_engine(json_any());
    CD_CHECK(array_engine.consumeText(deep_array));
    CD_CHECK(array_engine.state().accepting());
    CD_CHECK(cdtest::independent_validate(deep_array, *json_any(), error));
  }

  {
    const std::string documents[] = {
        "null", "true", "false", "0", "-123", "1.25e-3", "\"unicode ✅\"",
        "[]", "{}", "[1, true, null, \"x\"]",
        "{\"a\":{\"b\":[1,2,{\"c\":\"d\"}]}}"};
    for (const std::string& document : documents) {
      Config config;
      config.root_schema = json_any();
      CD_CHECK(config.stepText(document));
      CD_CHECK(config.accepting());
      std::string error;
      CD_CHECK(cdtest::independent_validate(document, *json_any(), error));
    }
  }
}
