#include "gv/value.hpp"
#include "gv/reader.hpp"
#include "gv_internal.hpp"

#include <cstdio>
#include <limits>
#include <sstream>

namespace gv {

// ---------------------------------------------------------------------------
// Diagnostic path helpers
// ---------------------------------------------------------------------------

std::string path_index(const std::string& path, std::size_t index) {
  std::ostringstream oss;
  oss << path << '[' << index << ']';
  return oss.str();
}

std::string path_member(const std::string& path, const char* label) {
  return path + "/" + label;
}

namespace {

struct Reject {
  ErrorCode code;
  std::string message;
};

[[noreturn]] void reject(ErrorCode code, std::string message) {
  throw Reject{code, std::move(message)};
}

bool all_zero(ByteSpan span, std::size_t offset, std::size_t length) {
  if (!span.in_bounds(offset, length)) return false;
  for (std::size_t i = 0; i < length; ++i) {
    if (span[offset + i] != 0) return false;
  }
  return true;
}

std::string width_name(unsigned w) { return std::to_string(w) + "-byte"; }

// ---------------------------------------------------------------------------
// Frame geometry resolution (reverse-order tail slots)
// ---------------------------------------------------------------------------

void read_logical_ends(ByteSpan span, unsigned width, std::size_t count,
                       std::vector<std::uint64_t>& ends) {
  const std::size_t S = span.size();
  ends.resize(count);
  for (std::size_t j = 0; j < count; ++j) {
    // Logical member j's end offset is stored at the tail-relative slot
    // S - (j+1)*width (table words were appended in reverse member order).
    const std::size_t pos = S - (j + 1) * width;
    std::uint64_t value = 0;
    if (!span.read_le(pos, width, value)) {
      reject(ErrorCode::FrameTruncated, "frame offset read out of bounds");
    }
    ends[j] = value;
  }
}

// ---------------------------------------------------------------------------
// Variant splitting
// ---------------------------------------------------------------------------

}  // namespace

bool split_variant(ByteSpan span, std::string& signature, ByteSpan& body,
                   ErrorCode& code, std::string& message) {
  const std::size_t L = span.size();
  std::size_t q = L;
  while (q > 0 && is_signature_grammar_char(static_cast<char>(span[q - 1]))) {
    --q;
  }
  if (q == L) {
    code = ErrorCode::VariantSplit;
    message = "variant payload has no type-signature suffix";
    return false;
  }
  if (q == 0 || span[q - 1] != 0) {
    code = ErrorCode::VariantSplit;
    message = "variant is missing the separator NUL before its signature";
    return false;
  }
  signature.assign(reinterpret_cast<const char*>(span.data() + q), L - q);
  body = span.slice(0, q - 1);
  return true;
}

namespace {

// ---------------------------------------------------------------------------
// Recursive normal-form validator
// ---------------------------------------------------------------------------

class Validator {
 public:
  explicit Validator(ValidateOptions options) : options_(options) {}

  void check_root(ByteSpan data, const Type& type) {
    check(data, type, 0, 0, "root");
  }

 private:
  ValidateOptions options_;

  void check(ByteSpan span, const Type& type, int depth,
             std::size_t variant_depth, const std::string& path) {
    if (depth > static_cast<int>(options_.max_recursion_depth)) {
      reject(ErrorCode::RecursionDepth,
             "structural nesting depth exceeds configured limit");
    }

    switch (type.kind) {
      case TypeKind::Bool:
      case TypeKind::Byte:
      case TypeKind::Int16:
      case TypeKind::UInt16:
      case TypeKind::Int32:
      case TypeKind::UInt32:
      case TypeKind::Int64:
      case TypeKind::UInt64:
      case TypeKind::Double:
        check_fixed_scalar(span, type, path);
        return;

      case TypeKind::String:
      case TypeKind::ObjectPath:
      case TypeKind::Signature:
        check_string_like(span, type, path);
        return;

      case TypeKind::Variant:
        check_variant(span, type, depth, variant_depth, path);
        return;

      case TypeKind::Maybe:
        if (span.empty()) return;  // nothing
        check(span, type.child(), depth + 1, variant_depth, path + "/m");
        return;

      case TypeKind::Array:
        if (type.child().fixed) {
          check_fixed_array(span, type, depth, variant_depth, path);
        } else {
          check_framed(span, type, depth, variant_depth, path);
        }
        return;

      case TypeKind::Tuple:
      case TypeKind::DictEntry:
        if (type.fixed) {
          check_fixed_composite(span, type, depth, variant_depth, path);
        } else {
          check_framed(span, type, depth, variant_depth, path);
        }
        return;
    }
    reject(ErrorCode::Internal, "unhandled type kind");
  }

  void check_fixed_scalar(ByteSpan span, const Type& type,
                          const std::string& path) {
    const std::size_t expected = type.fixed_size;
    if (span.size() < expected) {
      reject(ErrorCode::Truncated,
             path + ": expected " + std::to_string(expected) +
                 " bytes for " + type.to_string() + ", got " +
                 std::to_string(span.size()));
    }
    if (span.size() > expected) {
      reject(ErrorCode::OutOfBounds,
             path + ": trailing " + std::to_string(span.size() - expected) +
                 " byte(s) after fixed " + type.to_string());
    }
    std::uint64_t raw = 0;
    if (!span.read_le(0, static_cast<unsigned>(expected), raw)) {
      reject(ErrorCode::Truncated, path + ": scalar read failed");
    }
    if (type.kind == TypeKind::Bool && raw > 1) {
      reject(ErrorCode::BadBoolean,
             path + ": boolean byte must be 0 or 1, got " +
                 std::to_string(raw));
    }
  }

  void check_string_like(ByteSpan span, const Type& type,
                         const std::string& path) {
    if (span.empty()) {
      reject(ErrorCode::BadStringTerminator,
             path + ": empty string-like value lacks terminating NUL");
    }
    if (span[span.size() - 1] != 0) {
      reject(ErrorCode::BadStringTerminator,
             path + ": " + type.to_string() +
                 " is missing its trailing NUL terminator");
    }
    for (std::size_t i = 0; i + 1 < span.size(); ++i) {
      if (span[i] == 0) {
        reject(ErrorCode::BadStringTerminator,
               path + ": embedded NUL in " + type.to_string() + " content");
      }
    }
    ByteSpan content = span.slice(0, span.size() - 1);
    if (type.kind == TypeKind::String && options_.strict_utf8 &&
        !is_valid_utf8(content)) {
      reject(ErrorCode::BadUtf8, path + ": string is not valid UTF-8");
    }
    if (type.kind == TypeKind::ObjectPath && options_.strict_object_path &&
        !is_valid_object_path(content.as_string_view())) {
      reject(ErrorCode::BadObjectPath, path + ": invalid object path");
    }
    if (type.kind == TypeKind::Signature) {
      ParseResult inner = parse_type(content.as_string_view());
      if (!inner.ok) {
        reject(ErrorCode::BadSignatureContent,
               path + ": g payload is not a valid type signature: " +
                      inner.error);
      }
    }
  }

  void check_variant(ByteSpan span, const Type& type, int depth,
                    std::size_t variant_depth, const std::string& path) {
    (void)type;  // the inner type is recovered from the payload signature
    const std::size_t next_depth = variant_depth + 1;
    if (next_depth > options_.max_variant_depth) {
      reject(ErrorCode::VariantDepth,
             path + ": nested variant depth " + std::to_string(next_depth) +
                 " exceeds limit " +
                 std::to_string(options_.max_variant_depth));
    }
    std::string signature;
    ByteSpan body;
    ErrorCode code = ErrorCode::Ok;
    std::string message;
    if (!split_variant(span, signature, body, code, message)) {
      reject(code, path + ": " + message);
    }
    ParseResult inner = parse_type(signature);
    if (!inner.ok) {
      reject(ErrorCode::BadSignature,
             path + ": variant inner signature '" + signature +
                 "' is invalid: " + inner.error);
    }
    check(body, inner.type, depth + 1, next_depth, path + "/v<" + signature + ">");
  }

  void check_fixed_array(ByteSpan span, const Type& type, int depth,
                         std::size_t variant_depth, const std::string& path) {
    const Type& element = type.child();
    const std::size_t stride = element.fixed_size;
    if (stride == 0) reject(ErrorCode::Internal, path + ": zero fixed stride");
    if (span.size() % stride != 0) {
      reject(ErrorCode::FixedArrayShape,
             path + ": fixed-width array size " + std::to_string(span.size()) +
                 " is not an integral multiple of element size " +
                 std::to_string(stride));
    }
    const std::size_t count = span.size() / stride;
    for (std::size_t i = 0; i < count; ++i) {
      ByteSpan member = span.slice(i * stride, stride);
      check(member, element, depth + 1, variant_depth, path_index(path, i));
    }
  }

  // Validate an all-fixed tuple/dict entry (no frame table).
  void check_fixed_composite(ByteSpan span, const Type& type, int depth,
                             std::size_t variant_depth,
                             const std::string& path) {
    if (span.size() != type.fixed_size) {
      if (span.size() < type.fixed_size) {
        reject(ErrorCode::Truncated, path + ": fixed composite truncated");
      }
      reject(ErrorCode::OutOfBounds, path + ": fixed composite has trailing bytes");
    }
    std::size_t cursor = 0;
    for (std::size_t i = 0; i < type.children.size(); ++i) {
      const Type& member = type.children[i];
      const std::size_t start = align_up(cursor, member.alignment);
      if (start > span.size()) {
        reject(ErrorCode::Truncated, path + ": member alignment overruns slice");
      }
      if (!all_zero(span, cursor, start - cursor)) {
        reject(ErrorCode::BadAlignmentPadding,
               path + "/" + std::to_string(i) +
                   ": nonzero alignment padding before member");
      }
      const std::size_t end = start + member.fixed_size;
      if (end > span.size()) {
        reject(ErrorCode::Truncated, path + ": member extends past slice");
      }
      ByteSpan member_span = span.slice(start, member.fixed_size);
      check(member_span, member, depth + 1, variant_depth,
            path + "/m" + std::to_string(i));
      cursor = end;
    }
    // Trailing tuple alignment padding must be zero.
    if (cursor < span.size() && !all_zero(span, cursor, span.size() - cursor)) {
      reject(ErrorCode::BadAlignmentPadding,
             path + ": nonzero trailing alignment padding");
    }
  }

  // Validate a variable array or a framed tuple/dict entry.  Probes the four
  // possible tail widths and selects the interpretation that is fully
  // consistent; the width must then equal the minimal trial-and-error width.
  void check_framed(ByteSpan span, const Type& type, int depth,
                    std::size_t variant_depth, const std::string& path) {
    const std::size_t S = span.size();
    const bool is_array = type.kind == TypeKind::Array;
    const Type* element = is_array ? &type.child() : nullptr;
    const std::size_t expected_count =
        is_array ? std::numeric_limits<std::size_t>::max()
                 : type.static_frame_count();

    if (is_array && S == 0) {
      return;  // empty variable array: zero bytes, no table
    }
    if (!is_array && expected_count == 0) {
      reject(ErrorCode::Internal, path + ": framed composite without slots");
    }

    const unsigned rule_width = offset_width_for_size(S);
    const unsigned probe_order[5] = {rule_width, 1, 2, 4, 8};
    bool tried[9] = {false, false, false, false, false, false, false, false, false};
    Reject first_error{ErrorCode::FrameAnchor, "no usable frame interpretation"};
    bool have_error = false;

    for (unsigned raw_w : probe_order) {
      const unsigned w = raw_w;
      if (w == 0 || w > 8 || (w & (w - 1)) != 0) continue;
      if (tried[w]) continue;
      tried[w] = true;

      std::vector<FrameGeom> candidates;
      ErrorCode geom_code = ErrorCode::Ok;
      std::string geom_message;
      if (!resolve_frame_candidates(span, w, expected_count, candidates,
                                     geom_code, geom_message)) {
        if (!have_error) {
          first_error = Reject{geom_code, geom_message};
          have_error = true;
        }
        continue;
      }

      for (const FrameGeom& geom : candidates) {
        try {
          walk_frame_members(span, type, element, geom, depth, variant_depth,
                             path);
        } catch (const Reject& r) {
          if (!have_error) {
            first_error = r;
            have_error = true;
          }
          continue;
        }
        // Fully consistent interpretation.  Verify canonical minimality.
        const unsigned minimal =
            choose_frame_width(static_cast<std::uint64_t>(geom.body_end),
                               static_cast<std::uint64_t>(geom.count));
        if (minimal == 0 || w != minimal) {
          reject(ErrorCode::WidthContradiction,
                 path + ": tail offset width " + width_name(w) +
                     " contradicts the minimal canonical width " +
                     width_name(minimal == 0 ? 0 : minimal) +
                     " for body=" + std::to_string(geom.body_end) +
                     " slots=" + std::to_string(geom.count));
        }
        if (w != offset_width_for_size(static_cast<std::uint64_t>(S))) {
          reject(ErrorCode::WidthContradiction,
                  path + ": tail offset width is inconsistent with container "
                         "total size " + std::to_string(S));
        }
        return;  // canonical payload accepted
      }
    }

    if (have_error) throw first_error;
    reject(ErrorCode::FrameAnchor, path + ": frame table could not be parsed");
  }

  // Sequential member walk using a resolved geometry; mirrors the packer
  // layout exactly and recursively validates every member and padding byte.
  void walk_frame_members(ByteSpan span, const Type& type,
                          const Type* array_element, const FrameGeom& geom,
                          int depth, std::size_t variant_depth,
                          const std::string& path) {
    const std::size_t S = span.size();
    std::size_t cursor = 0;
    std::size_t slot = 0;

    if (type.kind == TypeKind::Array) {
      const Type& element = *array_element;
      for (std::size_t i = 0; i < geom.count; ++i) {
        const std::size_t start = align_up(cursor, element.alignment);
        if (start > S) reject(ErrorCode::Truncated, path + ": member align");
        if (!all_zero(span, cursor, start - cursor)) {
          reject(ErrorCode::BadAlignmentPadding,
                 path_index(path, i) + ": nonzero alignment padding");
        }
        if (i >= geom.ends.size()) {
          reject(ErrorCode::FrameCount, path + ": missing frame offset");
        }
        const std::uint64_t end64 = geom.ends[i];
        if (end64 < start || end64 > S) {
          reject(ErrorCode::FrameOutOfBounds,
                 path_index(path, i) + ": frame end out of range");
        }
        const std::size_t end = static_cast<std::size_t>(end64);
        ByteSpan member = span.slice(start, end - start);
        check(member, element, depth + 1, variant_depth, path_index(path, i));
        cursor = end;
      }
      if (cursor != geom.body_end) {
        reject(ErrorCode::FrameAnchor,
               path + ": last element end does not meet frame table base");
      }
      return;
    }

    const std::vector<Type>& members = type.children;
    for (std::size_t i = 0; i < members.size(); ++i) {
      const Type& member_type = members[i];
      const std::size_t start = align_up(cursor, member_type.alignment);
      if (start > S) reject(ErrorCode::Truncated, path + ": member align");
      if (!all_zero(span, cursor, start - cursor)) {
        reject(ErrorCode::BadAlignmentPadding,
               path + "/m" + std::to_string(i) +
                   ": nonzero alignment padding before member");
      }
      std::size_t end;
      if (member_type.fixed) {
        end = start + member_type.fixed_size;
        if (end < start || end > S) {
          reject(ErrorCode::Truncated,
                 path + "/m" + std::to_string(i) + ": fixed member overruns");
        }
        ByteSpan member_span = span.slice(start, member_type.fixed_size);
        check(member_span, member_type, depth + 1, variant_depth,
              path + "/m" + std::to_string(i));
      } else {
        if (slot >= geom.ends.size()) {
          reject(ErrorCode::FrameCount,
                 path + ": not enough frame offsets for variable member");
        }
        const std::uint64_t end64 = geom.ends[slot++];
        if (end64 < start || end64 > S) {
          reject(ErrorCode::FrameOutOfBounds,
                 path + "/m" + std::to_string(i) + ": frame end out of range");
        }
        end = static_cast<std::size_t>(end64);
        ByteSpan member_span = span.slice(start, end - start);
        check(member_span, member_type, depth + 1, variant_depth,
              path + "/m" + std::to_string(i));
      }
      cursor = end;
    }
    if (cursor != geom.body_end) {
      reject(ErrorCode::FrameCount,
             path + ": laid-out members end at " + std::to_string(cursor) +
                 " but frame table starts at " + std::to_string(geom.body_end));
    }
  }
};

}  // namespace

// ---------------------------------------------------------------------------
// Frame geometry resolution (public-internal, declared in gv_internal.hpp)
// ---------------------------------------------------------------------------

bool resolve_frame_candidates(ByteSpan span, unsigned width,
                             std::size_t expected_count,
                             std::vector<FrameGeom>& candidates,
                             ErrorCode& code, std::string& message) {
  candidates.clear();
  const std::size_t S = span.size();
  if (width != 1 && width != 2 && width != 4 && width != 8) {
    code = ErrorCode::WidthContradiction;
    message = "unsupported frame offset width";
    return false;
  }

  auto build_geom = [&](std::size_t k, std::size_t body_end) -> bool {
    FrameGeom geom;
    geom.width = width;
    geom.count = k;
    geom.body_end = body_end;
    if (k > 0) {
      const std::uint64_t table_bytes =
          static_cast<std::uint64_t>(k) * static_cast<std::uint64_t>(width);
      if (table_bytes > S) {
        code = ErrorCode::FrameTruncated;
        message = "frame offset table exceeds container slice";
        return false;
      }
      read_logical_ends(span, width, k, geom.ends);
      // Cheap invariants; reject() throws but we are outside the validator
      // try-block here, so replicate checks with error returns.
      for (std::size_t j = 0; j < geom.ends.size(); ++j) {
        if (geom.ends[j] > body_end) {
          code = ErrorCode::FrameOutOfBounds;
          message = "frame offset points beyond member region";
          return false;
        }
        if (j > 0 && geom.ends[j] < geom.ends[j - 1]) {
          code = ErrorCode::FrameNonMonotonic;
          message = "frame offsets are non-monotonic";
          return false;
        }
      }
    }
    candidates.push_back(std::move(geom));
    return true;
  };

  if (expected_count != std::numeric_limits<std::size_t>::max()) {
    const std::size_t k = expected_count;
    const std::uint64_t table_bytes =
        static_cast<std::uint64_t>(k) * static_cast<std::uint64_t>(width);
    if (table_bytes > S) {
      code = ErrorCode::FrameTruncated;
      message = "frame offset table exceeds container slice";
      return false;
    }
    const std::size_t body_end = S - static_cast<std::size_t>(table_bytes);
    return build_geom(k, body_end);
  }

  // Variable array: self-anchoring search over the possible slot count.
  const std::size_t max_k = S / width;
  bool found = false;
  for (std::size_t k = 1; k <= max_k; ++k) {
    const std::size_t anchor_pos = S - k * width;
    std::uint64_t anchor = 0;
    if (!span.read_le(anchor_pos, width, anchor)) continue;
    if (anchor != static_cast<std::uint64_t>(anchor_pos)) continue;
    std::vector<FrameGeom> before;
    // Build into a temporary to avoid partial candidates on invariant failure.
    FrameGeom geom;
    geom.width = width;
    geom.count = k;
    geom.body_end = anchor_pos;
    read_logical_ends(span, width, k, geom.ends);
    bool invariants_ok = true;
    for (std::size_t j = 0; j < geom.ends.size(); ++j) {
      if (geom.ends[j] > geom.body_end) { invariants_ok = false; break; }
      if (j > 0 && geom.ends[j] < geom.ends[j - 1]) {
        invariants_ok = false;
        break;
      }
    }
    if (!invariants_ok) continue;
    candidates.push_back(std::move(geom));
    found = true;
  }
  if (!found) {
    code = ErrorCode::FrameAnchor;
    message = "no self-consistent reverse frame anchor found";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Public validation entry points
// ---------------------------------------------------------------------------

ValidationReport validate(ByteSpan data, const Type& type,
                          const ValidateOptions& options) {
  ValidationReport report;
  try {
    Validator validator(options);
    validator.check_root(data, type);
    report.ok = true;
    report.code = ErrorCode::Ok;
  } catch (const Reject& r) {
    report.ok = false;
    report.code = r.code;
    report.message = r.message;
    // Path is embedded in the message by the recursive walker; keep the
    // structured path prefix for tooling by extracting before ": ".
    const std::string& msg = r.message;
    const std::size_t colon = msg.find(':');
    if (colon != std::string::npos && colon > 0) {
      report.path = msg.substr(0, colon);
      report.message = msg.substr(colon + 2);
    } else {
      report.path = "root";
      report.message = msg;
    }
  }
  return report;
}

ValidationReport validate(ByteSpan data, std::string_view signature,
                          const ValidateOptions& options) {
  ParseResult parsed = parse_type(signature);
  if (!parsed.ok) {
    ValidationReport report;
    report.ok = false;
    report.code = ErrorCode::BadSignature;
    report.message = parsed.error;
    report.path = "signature";
    return report;
  }
  return validate(data, parsed.type, options);
}

}  // namespace gv
