#include "test_support.hpp"

#include <vector>

using namespace cd;

namespace {

uint64_t rollback_rng(uint64_t& state) {
  state = state * 6364136223846793005ULL + 1442695040888963407ULL;
  return state;
}

}  // namespace

void run_rollback_tests() {
  TokenVocab vocab;
  const int eos_id = vocab.add("<eos>", true);
  const int open_brace = vocab.add("{");
  const int close_brace = vocab.add("}");
  const int open_bracket = vocab.add("[");
  const int close_bracket = vocab.add("]");
  const int colon = vocab.add(":");
  const int comma = vocab.add(",");
  const int name_key = vocab.add("\"name\"");
  const int value_key = vocab.add("\"value\"");
  const int tags_key = vocab.add("\"tags\"");
  const int utf8_element = vocab.add("\"é\"");
  const int emoji_element = vocab.add("\"😀\"");
  const int number_token = vocab.add("1");
  const int alice_token = vocab.add("\"Alice\"");
  const int invalid_number = vocab.add("01");
  const int invalid_object = vocab.add("{x}");
  (void)eos_id;

  ConstrainedDecoder decoder(vocab, json_any());
  const std::vector<int> path = {
      open_brace, name_key, colon, open_brace, value_key, colon,
      number_token, close_brace, comma, tags_key, colon, open_bracket,
      utf8_element, comma, emoji_element, close_bracket, close_brace};

  std::vector<DecoderSnapshot> snapshots;
  snapshots.push_back(decoder.snapshot());
  for (int token_id : path) {
    CD_CHECK(decoder.consume(token_id));
    snapshots.push_back(decoder.snapshot());
  }

  const std::string expected_document =
      "{\"name\":{\"value\":1},\"tags\":[\"é\",\"😀\"]}";
  CD_CHECK(decoder.output() == expected_document);
  std::string validator_error;
  CD_CHECK(cdtest::independent_validate(decoder.output(), *json_any(),
                                        validator_error));

  for (std::size_t index = 0; index < snapshots.size(); ++index) {
    decoder.restore(snapshots[index]);
    CD_CHECK(config_equal(decoder.pda().state(), *snapshots[index].pda_state));
    CD_CHECK(decoder.output().size() == snapshots[index].output_size);
  }

  uint64_t rng = 0xfeedfacecafebeefULL;
  for (int iteration = 0; iteration < 2000; ++iteration) {
    const std::size_t index =
        static_cast<std::size_t>(rollback_rng(rng) % snapshots.size());
    decoder.restore(snapshots[index]);
    CD_CHECK(config_equal(decoder.pda().state(), *snapshots[index].pda_state));
    CD_CHECK(decoder.output().size() == snapshots[index].output_size);

    if (index < path.size()) {
      const int next_token = path[index];
      CD_CHECK(decoder.consume(next_token));
      CD_CHECK(config_equal(decoder.pda().state(),
                            *snapshots[index + 1].pda_state));
      CD_CHECK(decoder.output().size() == snapshots[index + 1].output_size);
    }
  }

  {
    decoder.restore(snapshots[3]);
    CD_CHECK(decoder.output() == "{\"name\":");
    CD_CHECK(decoder.consume(alice_token));
    CD_CHECK(decoder.consume(close_brace));
    CD_CHECK(decoder.pda().state().accepting());
    const std::string branch_document = decoder.output();
    CD_CHECK(branch_document == "{\"name\":\"Alice\"}");
    std::string error;
    CD_CHECK(cdtest::independent_validate(branch_document, *json_any(), error));
  }

  {
    std::string branch_document = "{\"name\":\"Alice\"}";
    const DecoderSnapshot before_invalid = decoder.snapshot();
    const ConfigHandle state_before = decoder.pda().snapshot();
    CD_CHECK(!decoder.consume(invalid_number));
    CD_CHECK(decoder.output() == branch_document);
    CD_CHECK(config_equal(decoder.pda().state(), *state_before));
    CD_CHECK(!decoder.consume(invalid_object));
    CD_CHECK(config_equal(decoder.pda().state(), *state_before));
    decoder.restore(before_invalid);
    CD_CHECK(decoder.output() == branch_document);
  }

  {
    TokenVocab deep_vocab;
    const int deep_open = deep_vocab.add("{\"a\":");
    const int deep_one = deep_vocab.add("1");
    const int deep_close = deep_vocab.add("}");
    ConstrainedDecoder deep_decoder(std::move(deep_vocab), json_any());
    const std::size_t depth = 300;
    std::vector<DecoderSnapshot> deep_snapshots;
    deep_snapshots.push_back(deep_decoder.snapshot());
    for (std::size_t i = 0; i < depth; ++i) {
      CD_CHECK(deep_decoder.consume(deep_open));
      deep_snapshots.push_back(deep_decoder.snapshot());
    }
    CD_CHECK(deep_decoder.consume(deep_one));
    deep_snapshots.push_back(deep_decoder.snapshot());
    for (std::size_t i = 0; i < depth; ++i) {
      CD_CHECK(deep_decoder.consume(deep_close));
      deep_snapshots.push_back(deep_decoder.snapshot());
    }
    CD_CHECK(deep_decoder.pda().state().accepting());
    CD_CHECK(deep_decoder.output() == cdtest::make_deep_json(depth));

    uint64_t deep_rng = 0x12345678ULL;
    for (int iteration = 0; iteration < 500; ++iteration) {
      const std::size_t index =
          static_cast<std::size_t>(deep_rng % deep_snapshots.size());
      deep_rng = deep_rng * 6364136223846793005ULL + 1;
      deep_decoder.restore(deep_snapshots[index]);
      CD_CHECK(config_equal(deep_decoder.pda().state(),
                            *deep_snapshots[index].pda_state));
      CD_CHECK(deep_decoder.output().size() == deep_snapshots[index].output_size);
    }

    deep_decoder.restore(deep_snapshots.back());
    std::string error;
    CD_CHECK(cdtest::independent_validate(deep_decoder.output(), *json_any(),
                                          error));
  }
}
