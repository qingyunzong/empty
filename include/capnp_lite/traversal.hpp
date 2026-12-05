#pragma once

#include <cstdint>
#include <string>

#include "error.hpp"

namespace capnp_lite {

struct TraversalLimits {
  // Cap'n Proto's default traversal budget is 8 million words (64 MiB).
  std::uint64_t maxWords = 8u * 1024u * 1024u;
  std::uint16_t maxDepth = 64;
};

// Shared, mutable traversal budget. Every pointer dereference consumes the
// number of words occupied by the target struct/list. A budget is deliberately
// not memoized: re-visiting the same region through two different pointers
// consumes the budget twice, which defeats exponential amplification attacks.
class TraversalState {
 public:
  explicit TraversalState(TraversalLimits limits = TraversalLimits{})
      : limits_(limits), usedWords_(0) {
    if (limits_.maxDepth == 0u) {
      limits_.maxDepth = 1u;
    }
  }

  [[nodiscard]] const TraversalLimits& limits() const noexcept { return limits_; }
  [[nodiscard]] std::uint64_t remainingWords() const noexcept {
    return limits_.maxWords - usedWords_;
  }
  [[nodiscard]] std::uint64_t usedWords() const noexcept { return usedWords_; }

  void checkDepth(std::uint16_t depth) {
    if (depth == 0u || depth > limits_.maxDepth) {
      throw ValidationError(
          ErrorCode::NestingLimitExceeded,
          "nesting depth " + std::to_string(depth) + " exceeds limit " +
              std::to_string(limits_.maxDepth));
    }
  }

  // Consumes `words` from the shared budget for an object entered at `depth`
  // (root = 1). Throws before mutating when the budget is insufficient.
  void consume(std::uint64_t words, std::uint16_t depth) {
    checkDepth(depth);
    if (words > remainingWords()) {
      throw ValidationError(
          ErrorCode::TraversalLimitExceeded,
          "traversal needs " + std::to_string(words) + " words but only " +
              std::to_string(remainingWords()) + " remain (limit " +
              std::to_string(limits_.maxWords) + ")");
    }
    usedWords_ += words;
  }

 private:
  TraversalLimits limits_;
  std::uint64_t usedWords_;
};

}  // namespace capnp_lite
