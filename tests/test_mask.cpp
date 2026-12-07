#include "test_support.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

using namespace cd;

namespace {

uint64_t next_rng(uint64_t& state) {
  state = state * 6364136223846793005ULL + 1442695040888963407ULL;
  return state;
}

}  // namespace

void run_mask_tests() {
  cdtest::RichFixture fixture = cdtest::make_rich_fixture();
  MaskCompiler compiler(fixture.vocab);
  PdaEngine engine(fixture.schema);

  const int brace_id = cdtest::find_token_id(fixture.vocab, "{");
  const int bracket_id = cdtest::find_token_id(fixture.vocab, "[");
  const int quote_id = cdtest::find_token_id(fixture.vocab, "\"");
  const int number_id = cdtest::find_token_id(fixture.vocab, "1");
  const int complete_id = cdtest::find_token_id(
      fixture.vocab,
      "{\"name\":\"Alice\",\"age\":30,\"tags\":[\"a\",\"b\"],"
      "\"meta\":{\"ok\":true},\"payload\":{\"value\":1,\"label\":\"x\"}}");
  CD_CHECK(brace_id >= 0);
  CD_CHECK(bracket_id >= 0);
  CD_CHECK(quote_id >= 0);
  CD_CHECK(number_id >= 0);
  CD_CHECK(complete_id >= 0);
  CD_CHECK(fixture.eos_id >= 0);

  cdtest::check_mask_matches_brute_force(fixture.vocab, compiler, engine.state());
  std::shared_ptr<const TokenMask> initial_mask = compiler.compile(engine.state());
  CD_CHECK(initial_mask->is_legal(brace_id));
  CD_CHECK(!initial_mask->is_legal(bracket_id));
  CD_CHECK(!initial_mask->is_legal(quote_id));
  CD_CHECK(!initial_mask->is_legal(number_id));
  CD_CHECK(initial_mask->is_legal(complete_id));
  CD_CHECK(!initial_mask->is_legal(fixture.eos_id));

  std::vector<float> logits(fixture.vocab.size());
  std::iota(logits.begin(), logits.end(), 1.0f);
  const std::vector<float> original_logits = logits;
  initial_mask->apply_to_logits(logits);
  for (int id = 0; id < static_cast<int>(fixture.vocab.size()); ++id) {
    if (initial_mask->is_legal(id)) {
      CD_CHECK(logits[id] == original_logits[id]);
    } else {
      CD_CHECK(std::isinf(logits[id]) && logits[id] < 0.0f);
    }
  }

  CD_CHECK(engine.consumeText("{"));
  cdtest::check_mask_matches_brute_force(fixture.vocab, compiler, engine.state());
  std::shared_ptr<const TokenMask> object_open_mask = compiler.compile(engine.state());
  const int name_key_id = cdtest::find_token_id(fixture.vocab, "\"name\"");
  const int close_brace_id = cdtest::find_token_id(fixture.vocab, "}");
  CD_CHECK(object_open_mask->is_legal(name_key_id));
  CD_CHECK(!object_open_mask->is_legal(close_brace_id));

  CD_CHECK(engine.consumeText("\"name\""));
  cdtest::check_mask_matches_brute_force(fixture.vocab, compiler, engine.state());
  const int colon_id = cdtest::find_token_id(fixture.vocab, ":");
  const int cross_terminal_id =
      cdtest::find_token_id(fixture.vocab, ": {");
  auto colon_state_mask = compiler.compile(engine.state());
  CD_CHECK(colon_state_mask->is_legal(colon_id));
  CD_CHECK(!colon_state_mask->is_legal(cross_terminal_id));

  PdaEngine payload_engine(fixture.schema);
  CD_CHECK(payload_engine.consumeText("{\"payload\""));
  cdtest::check_mask_matches_brute_force(fixture.vocab, compiler,
                                         payload_engine.state());
  auto payload_colon_mask = compiler.compile(payload_engine.state());
  CD_CHECK(payload_colon_mask->is_legal(cross_terminal_id));
  CD_CHECK(payload_colon_mask->is_legal(colon_id));

  CD_CHECK(payload_engine.consumeText(": {"));
  cdtest::check_mask_matches_brute_force(fixture.vocab, compiler,
                                         payload_engine.state());
  CD_CHECK(payload_engine.state().mode == Mode::ObjectOpenKey);

  PdaEngine string_engine(fixture.schema);
  CD_CHECK(string_engine.consumeText("{\"name\":\""));
  cdtest::check_mask_matches_brute_force(fixture.vocab, compiler,
                                         string_engine.state());
  const int utf8_lead_id =
      cdtest::find_token_id(fixture.vocab, std::string("\xC3", 1));
  const int utf8_continuation_id =
      cdtest::find_token_id(fixture.vocab, std::string("\xA9", 1));
  const int standalone_quote_id = cdtest::find_token_id(fixture.vocab, "\"");
  auto inside_string_mask = compiler.compile(string_engine.state());
  CD_CHECK(inside_string_mask->is_legal(utf8_lead_id));
  CD_CHECK(inside_string_mask->is_legal(standalone_quote_id));

  CD_CHECK(string_engine.consumeText(std::string("\xC3", 1)));
  cdtest::check_mask_matches_brute_force(fixture.vocab, compiler,
                                         string_engine.state());
  auto partial_utf8_mask = compiler.compile(string_engine.state());
  CD_CHECK(partial_utf8_mask->is_legal(utf8_continuation_id));
  CD_CHECK(!partial_utf8_mask->is_legal(utf8_lead_id));

  CD_CHECK(string_engine.consumeText(std::string("\xA9", 1)));
  cdtest::check_mask_matches_brute_force(fixture.vocab, compiler,
                                         string_engine.state());
  CD_CHECK(string_engine.consumeText("\""));
  CD_CHECK(string_engine.state().mode == Mode::ObjectAfterValue);

  {
    cdtest::RichFixture cache_fixture = cdtest::make_rich_fixture();
    ConstrainedDecoder decoder(std::move(cache_fixture.vocab),
                               cache_fixture.schema);
    const auto first = decoder.current_mask();
    const std::size_t cache_after_first = decoder.masks().cache_size();
    const auto second = decoder.current_mask();
    CD_CHECK(cache_after_first == 1);
    CD_CHECK(first.get() == second.get());

    const int brace = cdtest::find_token_id(decoder.vocabulary(), "{");
    CD_CHECK(decoder.consume(brace));
    const auto changed = decoder.current_mask();
    CD_CHECK(changed.get() != first.get());
    const DecoderSnapshot initial_snapshot = decoder.snapshot();
    (void)initial_snapshot;

    DecoderSnapshot before_key = decoder.snapshot();
    const int name = cdtest::find_token_id(decoder.vocabulary(), "\"name\"");
    CD_CHECK(decoder.consume(name));
    const auto key_mask = decoder.current_mask();
    decoder.restore(before_key);
    const auto restored_mask = decoder.current_mask();
    CD_CHECK(restored_mask->bitmap() == changed->bitmap());
    CD_CHECK(restored_mask.get() == changed.get());
    CD_CHECK(key_mask.get() != changed.get());
  }

  {
    uint64_t rng = 0x123456789abcdef0ULL;
    for (int episode = 0; episode < 40; ++episode) {
      PdaEngine random_engine(fixture.schema);
      std::vector<ConfigHandle> history;
      for (int step = 0; step < 80; ++step) {
        cdtest::check_mask_matches_brute_force(
            fixture.vocab, compiler, random_engine.state());
        const auto mask = compiler.compile(random_engine.state());
        std::vector<int> legal = mask->legal_ids();
        if (legal.empty()) break;

        const uint64_t random_value = next_rng(rng);
        const int token_id =
            legal[static_cast<std::size_t>(random_value % legal.size())];
        if (token_id == fixture.eos_id) break;
        if (!random_engine.consumeText(fixture.vocab[token_id].text)) {
          CD_CHECK(false);
          break;
        }
        if (step % 11 == 10 && history.size() > 2) {
          const std::size_t target = random_value % history.size();
          random_engine.restore(history[target]);
          history.resize(target + 1);
        }
        history.push_back(random_engine.snapshot());
      }
    }
  }

  CD_CHECK(compiler.trie().node_count() > fixture.vocab.size());
}
