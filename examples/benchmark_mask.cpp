#include "cd/constrained_decoding.hpp"

#include <chrono>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace {

double elapsed_ms(const std::chrono::steady_clock::time_point& begin,
                  const std::chrono::steady_clock::time_point& end) {
  return std::chrono::duration<double, std::milli>(end - begin).count();
}

}  // namespace

int main() {
  cd::TokenVocab vocabulary;
  vocabulary.add("<eos>", true);
  vocabulary.add("{");
  vocabulary.add("}");
  vocabulary.add("[");
  vocabulary.add("]");
  vocabulary.add(":");
  vocabulary.add(",");
  vocabulary.add(": {");
  vocabulary.add(": [");

  for (int i = 0; i < 20000; ++i) {
    vocabulary.add("\"key_" + std::to_string(i) + "\"");
    vocabulary.add(std::to_string(i));
    vocabulary.add("{\"field_" + std::to_string(i) + "\":");
  }
  for (int i = 0; i < 256; ++i) {
    vocabulary.add(std::string(1, static_cast<char>(i)));
  }

  cd::MaskCompiler compiler(vocabulary);
  cd::Config root_state;
  root_state.root_schema = cd::json_any();

  const auto root_begin = std::chrono::steady_clock::now();
  std::shared_ptr<const cd::TokenMask> root_mask =
      compiler.compile(root_state);
  const auto root_end = std::chrono::steady_clock::now();

  const auto cache_begin = std::chrono::steady_clock::now();
  for (int i = 0; i < 1000; ++i) {
    std::shared_ptr<const cd::TokenMask> cached =
        compiler.compile(root_state);
    if (cached.get() != root_mask.get()) {
      std::cerr << "cache identity failure\n";
      return 1;
    }
  }
  const auto cache_end = std::chrono::steady_clock::now();

  std::vector<float> logits(vocabulary.size());
  std::iota(logits.begin(), logits.end(), 0.0F);
  const auto apply_begin = std::chrono::steady_clock::now();
  root_mask->apply_to_logits(logits);
  const auto apply_end = std::chrono::steady_clock::now();

  cd::PdaEngine deep_engine(cd::json_any());
  for (int depth = 0; depth < 200; ++depth) {
    if (!deep_engine.consumeText("{\"a\":")) {
      std::cerr << "failed to build deep benchmark state: "
                << deep_engine.last_error() << '\n';
      return 2;
    }
  }
  std::size_t stack_depth = 0;
  for (auto node = deep_engine.state().stack; node != nullptr;
       node = node->below) {
    ++stack_depth;
  }

  const auto deep_begin = std::chrono::steady_clock::now();
  std::shared_ptr<const cd::TokenMask> deep_mask =
      compiler.compile(deep_engine.state());
  const auto deep_end = std::chrono::steady_clock::now();

  std::cout << "vocab_tokens=" << vocabulary.size() << '\n';
  std::cout << "trie_nodes=" << compiler.trie().node_count() << '\n';
  std::cout << "root_legal_tokens=" << root_mask->legal_count() << '\n';
  std::cout << "root_first_compile_ms=" << elapsed_ms(root_begin, root_end)
            << '\n';
  std::cout << "1000_cache_lookups_ms=" << elapsed_ms(cache_begin, cache_end)
            << '\n';
  std::cout << "apply_logits_ms=" << elapsed_ms(apply_begin, apply_end)
            << '\n';
  std::cout << "deep_stack_depth=" << stack_depth << '\n';
  std::cout << "deep_legal_tokens=" << deep_mask->legal_count() << '\n';
  std::cout << "deep_first_compile_ms=" << elapsed_ms(deep_begin, deep_end)
            << '\n';
  return 0;
}
