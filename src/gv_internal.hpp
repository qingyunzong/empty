#pragma once

#include "gv/gv.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gv {

// Resolved geometry of a reverse-order frame table.
struct FrameGeom {
  unsigned width = 1;
  std::size_t count = 0;          // k framed slots
  std::size_t body_end = 0;       // B: start of the table (== S - k*w)
  std::vector<std::uint64_t> ends;  // logical end offsets E[0..k-1]
};

// Resolve geometrically-consistent reverse frame tables for a container span
// using the given entry width.
//
// `expected_count`:
//   * for tuples/dict entries the number of variable members (exact);
//   * SIZE_MAX for variable arrays, where the table is self-anchoring and
//     every candidate k satisfying the anchor invariant is returned.
//
// Candidates already satisfy the cheap invariants (exact fit, anchor for
// arrays, in-bounds, non-decreasing logical ends).  Full recursive content
// validation is performed by the caller.
bool resolve_frame_candidates(ByteSpan span, unsigned width,
                              std::size_t expected_count,
                              std::vector<FrameGeom>& candidates,
                              ErrorCode& code, std::string& message);

// Split a `v` payload into (inner body, inner type signature).  The canonical
// layout is [body][0x00][signature bytes] with no trailing NUL.  The signature
// is the trailing run of grammar characters; the byte immediately before it
// must be the separator NUL.
bool split_variant(ByteSpan span, std::string& signature, ByteSpan& body,
                   ErrorCode& code, std::string& message);

// Append a path segment to a diagnostic path.
std::string path_index(const std::string& path, std::size_t index);
std::string path_member(const std::string& path, const char* label);

}  // namespace gv
