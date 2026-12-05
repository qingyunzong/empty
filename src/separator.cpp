#include "sstable/separator.h"

#include "sstable/byte_utils.h"

namespace sstable {

namespace {

std::string IncrementPrefix(std::string_view key, size_t index) {
  std::string result(key.substr(0, index + 1));
  const unsigned char byte = static_cast<unsigned char>(result[index]);
  result[index] = static_cast<char>(byte + 1u);
  return result;
}

}  // namespace

std::string FindShortestSeparator(std::string_view last_key_in_block,
                                 std::string_view first_key_in_next_block) {
  if (CompareBytes(last_key_in_block, first_key_in_next_block) >= 0) {
    return std::string(last_key_in_block);
  }

  size_t common_prefix = 0;
  while (common_prefix < last_key_in_block.size() &&
         common_prefix < first_key_in_next_block.size() &&
         last_key_in_block[common_prefix] ==
             first_key_in_next_block[common_prefix]) {
    ++common_prefix;
  }

  // One key is a prefix of the other. Because the boundary is ordered, the
  // last key is the shorter prefix and is itself the shortest valid bound.
  if (common_prefix == last_key_in_block.size() ||
      common_prefix == first_key_in_next_block.size()) {
    return std::string(last_key_in_block);
  }

  const size_t divergence = common_prefix;
  const std::string first_candidate =
      IncrementPrefix(last_key_in_block, divergence);
  if (CompareBytes(first_candidate, first_key_in_next_block) < 0) {
    return first_candidate;
  }

  // The direct increment equals the next block's first key only when that
  // key ends at the divergence byte. A later incrementable byte can produce
  // a strictly shorter separator than retaining the whole last key.
  for (size_t index = divergence + 1;
       index < last_key_in_block.size(); ++index) {
    if (static_cast<unsigned char>(last_key_in_block[index]) == 0xffu) {
      continue;
    }
    std::string candidate = IncrementPrefix(last_key_in_block, index);
    if (candidate.size() < last_key_in_block.size()) {
      return candidate;
    }
    break;
  }

  return std::string(last_key_in_block);
}

std::string FindShortSuccessor(std::string_view key) {
  for (size_t index = 0; index < key.size(); ++index) {
    if (static_cast<unsigned char>(key[index]) != 0xffu) {
      return IncrementPrefix(key, index);
    }
  }

  std::string successor(key);
  successor.push_back('\x00');
  return successor;
}

}  // namespace sstable
