#pragma once

#include <string>
#include <string_view>

namespace sstable {

// Returns a shortest byte string s such that:
//   last_key_in_block <= s < first_key_in_next_block
// using unsigned byte lexicographic order. The inputs must satisfy
// last_key_in_block < first_key_in_next_block for valid SSTable boundaries.
std::string FindShortestSeparator(std::string_view last_key_in_block,
                                 std::string_view first_key_in_next_block);

// Returns a shortest byte string strictly greater than key. Unlike the
// common prefix-only implementation, an all-0xff key gets a longer successor.
std::string FindShortSuccessor(std::string_view key);

}  // namespace sstable
