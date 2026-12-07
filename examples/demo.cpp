#include "cd/constrained_decoding.hpp"

#include "../tests/independent_validator.hpp"

#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

int main() {
  auto schema = cd::json_object(
      {cd::json_property("name", cd::json_string()),
       cd::json_property("age", cd::json_number())},
      {"name", "age"}, false);

  cd::TokenVocab vocabulary;
  const int eos_id = vocabulary.add("<eos>", true);
  vocabulary.add("{");
  vocabulary.add("}");
  vocabulary.add("[");
  vocabulary.add("\"Alice\"");
  vocabulary.add("\"name\"");
  vocabulary.add(":");
  vocabulary.add(",");
  vocabulary.add("\"age\"");
  vocabulary.add("42");
  (void)eos_id;

  cd::ConstrainedDecoder decoder(std::move(vocabulary), schema);

  for (int step = 0; step < 32; ++step) {
    const std::shared_ptr<const cd::TokenMask> mask = decoder.current_mask();
    std::vector<float> logits(decoder.vocabulary().size(), 0.0F);
    if (!decoder.apply_current_mask(logits)) {
      std::cerr << "logit size mismatch\n";
      return 2;
    }

    int chosen = -1;
    float best_logit = -std::numeric_limits<float>::infinity();
    for (int id = 0; id < static_cast<int>(logits.size()); ++id) {
      if (logits[id] > best_logit) {
        best_logit = logits[id];
        chosen = id;
      }
    }

    const cd::TokenSpec& token = decoder.vocabulary()[chosen];
    std::cout << "step=" << step << " id=" << chosen
              << " legal_tokens=" << mask->legal_count() << " text=";
    if (token.stop) {
      std::cout << "<EOS>";
    } else {
      for (unsigned char byte : token.text) {
        if (byte == '"' || byte == '\\') std::cout << '\\';
        std::cout << static_cast<char>(byte);
      }
    }
    std::cout << '\n';

    if (!decoder.consume(chosen)) {
      std::cerr << "mask-selected token was rejected by PDA\n";
      return 3;
    }
    if (token.stop) {
      break;
    }
  }

  std::cout << "generated: " << decoder.output() << '\n';
  std::string validation_error;
  const bool valid = cdtest::independent_validate(
      decoder.output(), *schema, validation_error);
  std::cout << "independent strict validation: "
            << (valid ? "PASS" : ("FAIL: " + validation_error)) << '\n';
  return valid ? 0 : 1;
}
