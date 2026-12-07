#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace cd {

struct TokenSpec {
  std::string text;
  bool stop = false;
};

class TokenVocab {
 public:
  int add(std::string text, bool stop = false) {
    tokens_.push_back(TokenSpec{std::move(text), stop});
    return static_cast<int>(tokens_.size()) - 1;
  }

  const TokenSpec& operator[](int id) const { return tokens_.at(id); }
  const TokenSpec& at(int id) const { return tokens_.at(id); }
  std::size_t size() const { return tokens_.size(); }
  bool is_stop(int id) const { return tokens_.at(id).stop; }

 private:
  std::vector<TokenSpec> tokens_;
};

struct TrieEdge {
  uint8_t byte = 0;
  int child = -1;
};

struct TrieNode {
  std::vector<TrieEdge> edges;
  std::vector<int> token_ids;
};

class TokenTrie {
 public:
  TokenTrie() { nodes_.emplace_back(); }

  explicit TokenTrie(const TokenVocab& vocab) : TokenTrie() {
    for (int id = 0; id < static_cast<int>(vocab.size()); ++id) {
      const TokenSpec& token = vocab[id];
      if (token.stop || token.text.empty()) {
        continue;
      }
      int node = root();
      for (const unsigned char byte : token.text) {
        node = get_or_create_child(node, static_cast<uint8_t>(byte));
      }
      nodes_[node].token_ids.push_back(id);
    }
  }

  int root() const { return 0; }
  const TrieNode& node(int id) const { return nodes_.at(id); }
  std::size_t node_count() const { return nodes_.size(); }

  int find_child(int node, uint8_t byte) const {
    const std::vector<TrieEdge>& edges = nodes_.at(node).edges;
    auto it = std::lower_bound(
        edges.begin(), edges.end(), byte,
        [](const TrieEdge& edge, uint8_t value) { return edge.byte < value; });
    if (it != edges.end() && it->byte == byte) {
      return it->child;
    }
    return -1;
  }

 private:
  int get_or_create_child(int node, uint8_t byte) {
    const int existing = find_child(node, byte);
    if (existing >= 0) {
      return existing;
    }

    const int child = static_cast<int>(nodes_.size());
    nodes_.emplace_back();

    std::vector<TrieEdge>& edges = nodes_[node].edges;
    auto position = std::lower_bound(
        edges.begin(), edges.end(), byte,
        [](const TrieEdge& edge, uint8_t value) { return edge.byte < value; });
    edges.insert(position, TrieEdge{byte, child});
    return child;
  }

  std::vector<TrieNode> nodes_;
};

}  // namespace cd
