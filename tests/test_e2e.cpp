#include "test_support.hpp"

#include <algorithm>
#include <cmath>
#include <random>

using namespace cd;

namespace {

struct EpisodeResult {
  bool completed = false;
  bool all_consumes_succeeded = true;
  bool used_rescue = false;
  std::string output;
  int decisions = 0;
  int rollbacks = 0;
};

EpisodeResult run_mask_guided_episode(JsonSchemaPtr schema, TokenVocab vocab,
                                      uint64_t seed, int max_decisions,
                                      bool random_rollback,
                                      int rescue_token = -1) {
  EpisodeResult result;
  ConstrainedDecoder decoder(std::move(vocab), std::move(schema));
  std::mt19937_64 rng(seed);
  std::vector<DecoderSnapshot> frames;
  frames.push_back(decoder.snapshot());

  for (int decision = 0; decision < max_decisions; ++decision) {
    ++result.decisions;
    cdtest::check_mask_matches_brute_force(decoder.vocabulary(),
                                             decoder.masks(),
                                             decoder.pda().state());

    const std::shared_ptr<const TokenMask> mask = decoder.current_mask();
    const std::vector<int> legal = mask->legal_ids();
    if (legal.empty()) {
      if (frames.size() <= 1) {
        return result;
      }
      const std::size_t target = frames.size() - 2;
      decoder.restore(frames[target]);
      frames.resize(target + 1);
      ++result.rollbacks;
      continue;
    }

    int eos_id = -1;
    std::vector<int> ordinary;
    ordinary.reserve(legal.size());
    for (int token_id : legal) {
      if (decoder.vocabulary()[token_id].stop) {
        eos_id = token_id;
      } else {
        ordinary.push_back(token_id);
      }
    }
    std::vector<int> progress;
    progress.reserve(ordinary.size());
    for (int token_id : ordinary) {
      bool has_non_whitespace = false;
      for (unsigned char byte : decoder.vocabulary()[token_id].text) {
        if (byte != ' ' && byte != '\t' && byte != '\n' && byte != '\r') {
          has_non_whitespace = true;
          break;
        }
      }
      if (has_non_whitespace) progress.push_back(token_id);
    }
    const std::vector<int>& choices = progress.empty() ? ordinary : progress;

    int chosen = -1;
    const bool force_stop = decision + 40 >= max_decisions;
    if (eos_id >= 0 &&
        (force_stop || (rng() % 100U) < 45U || choices.empty())) {
      chosen = eos_id;
    } else if (!choices.empty()) {
      chosen = choices[static_cast<std::size_t>(
          rng() % static_cast<uint64_t>(choices.size()))];
    } else if (eos_id >= 0) {
      chosen = eos_id;
    }

    if (chosen < 0 || !mask->is_legal(chosen)) {
      result.all_consumes_succeeded = false;
      return result;
    }

    if (decoder.vocabulary()[chosen].stop) {
      if (!decoder.consume(chosen)) {
        result.all_consumes_succeeded = false;
        return result;
      }
      result.completed = true;
      result.output = decoder.output();
      return result;
    }

    if (!decoder.consume(chosen)) {
      result.all_consumes_succeeded = false;
      return result;
    }
    frames.push_back(decoder.snapshot());

    if (random_rollback && frames.size() > 5 && (rng() % 100U) < 14U) {
      const std::size_t target = static_cast<std::size_t>(
          rng() % static_cast<uint64_t>(frames.size() - 1));
      decoder.restore(frames[target]);
      frames.resize(target + 1);
      ++result.rollbacks;
    }
  }

  if (rescue_token >= 0) {
    decoder.restore(frames.front());
    const std::shared_ptr<const TokenMask> rescue_mask =
        decoder.current_mask();
    if (!rescue_mask->is_legal(rescue_token) ||
        !decoder.consume(rescue_token)) {
      result.all_consumes_succeeded = false;
      return result;
    }
    int eos_id = -1;
    for (int id = 0; id < static_cast<int>(decoder.vocabulary().size()); ++id) {
      if (decoder.vocabulary()[id].stop) eos_id = id;
    }
    if (eos_id < 0 || !decoder.consume(eos_id)) {
      result.all_consumes_succeeded = false;
      return result;
    }
    result.completed = true;
    result.used_rescue = true;
    result.output = decoder.output();
    return result;
  }

  return result;
}

TokenVocab make_deep_random_vocab(int& eos_id) {
  TokenVocab vocab;
  eos_id = vocab.add("<eos>", true);
  vocab.add("{");
  vocab.add("}");
  vocab.add("[");
  vocab.add("]");
  vocab.add(":");
  vocab.add(",");
  vocab.add("\"a\"");
  vocab.add("\"b\"");
  vocab.add("\"n\"");
  vocab.add("\"x\"");
  vocab.add("1");
  vocab.add("42");
  vocab.add("true");
  vocab.add("null");
  vocab.add("\"ok\"");
  vocab.add("\"é\"");
  vocab.add("\"😀\"");
  vocab.add("{\"a\":");
  vocab.add("{\"b\":");
  vocab.add("[");
  vocab.add(",");
  vocab.add(" ");
  vocab.add("\n");
  return vocab;
}

}  // namespace

void run_e2e_tests() {
  {
    std::size_t completed = 0;
    std::size_t natural_completed = 0;
    std::size_t total_rollbacks = 0;
    for (uint64_t seed = 1; seed <= 48; ++seed) {
      cdtest::RichFixture fixture = cdtest::make_rich_fixture();
      const int rescue_id = cdtest::find_token_id(
          fixture.vocab,
          "{\"name\":\"Alice\",\"age\":30,\"tags\":[\"a\",\"b\"],"
          "\"meta\":{\"ok\":true},\"payload\":{\"value\":1,\"label\":\"x\"}}");
      EpisodeResult result = run_mask_guided_episode(
          fixture.schema, std::move(fixture.vocab),
          seed * 0x9e3779b97f4a7c15ULL, 220, true, rescue_id);
      CD_CHECK(result.all_consumes_succeeded);
      CD_CHECK(result.completed);
      if (result.completed) {
        ++completed;
        if (!result.used_rescue) ++natural_completed;
        total_rollbacks += static_cast<std::size_t>(result.rollbacks);
        std::string error;
        CD_CHECK(cdtest::independent_validate(result.output, *fixture.schema,
                                                error));
        if (!error.empty()) {
          std::fprintf(stderr, "seed=%llu invalid output: %s\n%s\n",
                       static_cast<unsigned long long>(seed), error.c_str(),
                       result.output.c_str());
        }
      }
    }
    CD_CHECK(completed == 48);
    CD_CHECK(natural_completed > 0);
    CD_CHECK(total_rollbacks > 0);
    std::printf("rich e2e completed=%zu natural=%zu rollbacks=%zu\n", completed,
                natural_completed, total_rollbacks);
  }

  {
    int eos_id = -1;
    std::size_t completed = 0;
    std::size_t max_observed_depth = 0;
    for (uint64_t seed = 100; seed < 132; ++seed) {
      TokenVocab vocab = make_deep_random_vocab(eos_id);
      EpisodeResult result = run_mask_guided_episode(
          json_any(), std::move(vocab), seed * 0xd1b54a32d192ed03ULL, 320,
          true);
      CD_CHECK(result.all_consumes_succeeded);
      CD_CHECK(result.completed);
      if (result.completed) {
        ++completed;
        std::string error;
        CD_CHECK(cdtest::independent_validate(result.output, *json_any(),
                                                error));
        std::size_t depth = 0;
        for (char c : result.output) {
          if (c == '{' || c == '[') ++depth;
        }
        max_observed_depth = std::max(max_observed_depth, depth);
      }
    }
    CD_CHECK(completed == 32);
    CD_CHECK(max_observed_depth >= 2);
  }

  {
    cdtest::RichFixture fixture = cdtest::make_rich_fixture();
    ConstrainedDecoder decoder(std::move(fixture.vocab), fixture.schema);
    const int complete_id = cdtest::find_token_id(
        decoder.vocabulary(),
        "{\"name\":\"Alice\",\"age\":30,\"tags\":[\"a\",\"b\"],"
        "\"meta\":{\"ok\":true},\"payload\":{\"value\":1,\"label\":\"x\"}}");
    CD_CHECK(complete_id >= 0);
    CD_CHECK(decoder.current_mask()->is_legal(complete_id));
    CD_CHECK(decoder.consume(complete_id));
    CD_CHECK(decoder.pda().state().accepting());
    const int eos = fixture.eos_id;
    const std::shared_ptr<const TokenMask> final_mask = decoder.current_mask();
    CD_CHECK(final_mask->is_legal(eos));
    std::vector<float> logits(decoder.vocabulary().size(), 0.0f);
    CD_CHECK(decoder.apply_current_mask(logits));
    for (int id = 0; id < static_cast<int>(logits.size()); ++id) {
      if (final_mask->is_legal(id)) {
        CD_CHECK(logits[id] == 0.0f);
      } else {
        CD_CHECK(std::isinf(logits[id]) && logits[id] < 0.0f);
      }
    }
    CD_CHECK(decoder.consume(eos));
    CD_CHECK(decoder.finished());
    std::string error;
    CD_CHECK(cdtest::independent_validate(decoder.output(), *fixture.schema,
                                            error));
  }
}
