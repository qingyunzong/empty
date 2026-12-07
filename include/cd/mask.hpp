#pragma once

#include "pda.hpp"
#include "vocab_trie.hpp"

#include <cmath>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace cd {

class TokenMask {
 public:
  explicit TokenMask(std::size_t vocab_size = 0)
      : vocab_size_(vocab_size),
        words_((vocab_size + 63) / 64, 0) {}

  void set_legal(int token_id) {
    if (token_id < 0 || static_cast<std::size_t>(token_id) >= vocab_size_) {
      throw std::out_of_range("token id outside mask vocabulary");
    }
    words_[static_cast<std::size_t>(token_id) >> 6] |=
        uint64_t{1} << (static_cast<unsigned>(token_id) & 63U);
  }

  bool is_legal(int token_id) const {
    if (token_id < 0 || static_cast<std::size_t>(token_id) >= vocab_size_) {
      return false;
    }
    return (words_[static_cast<std::size_t>(token_id) >> 6] >>
            (static_cast<unsigned>(token_id) & 63U)) &
           uint64_t{1};
  }

  std::size_t vocab_size() const { return vocab_size_; }
  const std::vector<uint64_t>& bitmap() const { return words_; }

  std::size_t legal_count() const {
    std::size_t count = 0;
    for (uint64_t word : words_) {
      count += static_cast<std::size_t>(std::bitset<64>(word).count());
    }
    return count;
  }

  std::vector<int> legal_ids() const {
    std::vector<int> result;
    result.reserve(legal_count());
    for (int id = 0; id < static_cast<int>(vocab_size_); ++id) {
      if (is_legal(id)) {
        result.push_back(id);
      }
    }
    return result;
  }

  void apply_to_logits(std::vector<float>& logits) const {
    if (logits.size() != vocab_size_) {
      throw std::invalid_argument("logits size does not match token vocabulary");
    }
    const float negative_infinity =
        -std::numeric_limits<float>::infinity();
    for (int id = 0; id < static_cast<int>(vocab_size_); ++id) {
      if (!is_legal(id)) {
        logits[static_cast<std::size_t>(id)] = negative_infinity;
      }
    }
  }

  void apply_to_logits(std::vector<double>& logits) const {
    if (logits.size() != vocab_size_) {
      throw std::invalid_argument("logits size does not match token vocabulary");
    }
    const double negative_infinity =
        -std::numeric_limits<double>::infinity();
    for (int id = 0; id < static_cast<int>(vocab_size_); ++id) {
      if (!is_legal(id)) {
        logits[static_cast<std::size_t>(id)] = negative_infinity;
      }
    }
  }

 private:
  std::size_t vocab_size_;
  std::vector<uint64_t> words_;
};

class MaskCompiler {
 public:
  explicit MaskCompiler(const TokenVocab& vocab)
      : vocab_(vocab), trie_(vocab) {}

  std::shared_ptr<const TokenMask> compile(const Config& state) {
    auto cached = cache_.find(state);
    if (cached != cache_.end()) {
      return cached->second;
    }

    auto mask = std::make_shared<TokenMask>(vocab_.size());
    walk_trie(trie_.root(), state, *mask);

    if (state.accepting()) {
      for (int id = 0; id < static_cast<int>(vocab_.size()); ++id) {
        if (vocab_[id].stop) {
          mask->set_legal(id);
        }
      }
    }

    auto [position, inserted] = cache_.emplace(state, mask);
    (void)inserted;
    return position->second;
  }

  std::size_t cache_size() const { return cache_.size(); }
  void clear_cache() { cache_.clear(); }
  const TokenTrie& trie() const { return trie_; }

 private:
  void walk_trie(int node, const Config& state, TokenMask& mask) const {
    const TrieNode& trie_node = trie_.node(node);
    for (int token_id : trie_node.token_ids) {
      mask.set_legal(token_id);
    }

    for (const TrieEdge& edge : trie_node.edges) {
      Config next_state = state;
      if (next_state.stepByte(edge.byte)) {
        walk_trie(edge.child, next_state, mask);
      }
    }
  }

  const TokenVocab& vocab_;
  TokenTrie trie_;
  std::unordered_map<Config, std::shared_ptr<const TokenMask>, std::hash<Config>>
      cache_;
};

inline int sample_uniform_legal(const TokenMask& mask, std::uint64_t& rng_state) {
  const std::vector<int> legal = mask.legal_ids();
  if (legal.empty()) {
    return -1;
  }
  rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
  const std::size_t index = static_cast<std::size_t>(
      (rng_state >> 33) % static_cast<std::uint64_t>(legal.size()));
  return legal[index];
}

}  // namespace cd
