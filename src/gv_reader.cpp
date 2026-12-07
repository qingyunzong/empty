#include "gv/reader.hpp"
#include "gv_internal.hpp"

#include <cstring>
#include <limits>

namespace gv {

// ---------------------------------------------------------------------------
// Reader scalar / string access
// ---------------------------------------------------------------------------

bool Reader::read_bool(bool& out) const {
  std::uint8_t value = 0;
  if (!data_.read_u8(0, value)) return false;
  out = value != 0;
  return true;
}

bool Reader::read_u8(std::uint8_t& out) const {
  return data_.read_u8(0, out);
}

bool Reader::read_i16(std::int16_t& out) const {
  std::uint64_t raw = 0;
  if (!data_.read_le(0, 2, raw)) return false;
  std::uint16_t u = static_cast<std::uint16_t>(raw);
  std::memcpy(&out, &u, sizeof(out));
  return true;
}

bool Reader::read_u16(std::uint16_t& out) const {
  std::uint64_t raw = 0;
  if (!data_.read_le(0, 2, raw)) return false;
  out = static_cast<std::uint16_t>(raw);
  return true;
}

bool Reader::read_i32(std::int32_t& out) const {
  std::uint64_t raw = 0;
  if (!data_.read_le(0, 4, raw)) return false;
  std::uint32_t u = static_cast<std::uint32_t>(raw);
  std::memcpy(&out, &u, sizeof(out));
  return true;
}

bool Reader::read_u32(std::uint32_t& out) const {
  std::uint64_t raw = 0;
  if (!data_.read_le(0, 4, raw)) return false;
  out = static_cast<std::uint32_t>(raw);
  return true;
}

bool Reader::read_i64(std::int64_t& out) const {
  std::uint64_t raw = 0;
  if (!data_.read_le(0, 8, raw)) return false;
  std::memcpy(&out, &raw, sizeof(out));
  return true;
}

bool Reader::read_u64(std::uint64_t& out) const {
  return data_.read_le(0, 8, out);
}

bool Reader::read_double(double& out) const {
  std::uint64_t raw = 0;
  if (!data_.read_le(0, 8, raw)) return false;
  std::memcpy(&out, &raw, sizeof(out));
  return true;
}

std::string_view Reader::read_string() const {
  const std::size_t n = data_.size();
  if (n == 0 || data_[n - 1] != 0) return {};
  return std::string_view(reinterpret_cast<const char*>(data_.data()), n - 1);
}

ArrayReader Reader::array() const {
  if (!type_ || type_->kind != TypeKind::Array) return ArrayReader();
  return ArrayReader(data_, type_->child());
}

TupleReader Reader::tuple() const {
  if (!type_ || (type_->kind != TypeKind::Tuple &&
                 type_->kind != TypeKind::DictEntry)) {
    return TupleReader();
  }
  return TupleReader(data_, *type_);
}

MaybeReader Reader::maybe() const {
  if (!type_ || type_->kind != TypeKind::Maybe) return MaybeReader();
  return MaybeReader(data_, type_->child());
}

VariantReader Reader::variant() const {
  if (!type_ || type_->kind != TypeKind::Variant) return VariantReader();
  return VariantReader(data_);
}

// ---------------------------------------------------------------------------
// ArrayReader: O(1) indexed element lookup via tail slots
// ---------------------------------------------------------------------------

ArrayReader::ArrayReader(ByteSpan data, const Type& element_type)
    : data_(data), element_(&element_type) {
  variable_ = !element_type.fixed;
  if (!variable_) {
    fixed_stride_ = element_type.fixed_size;
    if (fixed_stride_ > 0 && data_.size() % fixed_stride_ == 0) {
      count_ = data_.size() / fixed_stride_;
      resolved_ = true;
    }
    return;
  }
  if (data_.size() == 0) {
    // Empty variable-length array: zero bytes and no frame table.
    count_ = 0;
    resolved_ = true;
    return;
  }
  width_ = offset_width_for_size(data_.size());
  std::vector<FrameGeom> candidates;
  ErrorCode code = ErrorCode::Ok;
  std::string message;
  if (resolve_frame_candidates(data_, width_,
                                std::numeric_limits<std::size_t>::max(),
                                candidates, code, message) &&
      !candidates.empty()) {
    count_ = candidates.front().count;
    resolved_ = true;
  }
}

Reader ArrayReader::at(std::size_t index) const {
  if (!resolved_ || index >= count_ || element_ == nullptr) return Reader();
  const Type& element = *element_;

  if (!variable_) {
    const std::size_t offset = index * fixed_stride_;
    return Reader(data_.slice(offset, fixed_stride_), element);
  }

  const std::size_t S = data_.size();
  const unsigned w = width_;
  std::uint64_t end_value = 0;
  if (!data_.read_le(S - (index + 1) * w, w, end_value)) return Reader();
  std::size_t start = 0;
  if (index > 0) {
    std::uint64_t previous_end = 0;
    if (!data_.read_le(S - index * w, w, previous_end)) return Reader();
    start = align_up(static_cast<std::size_t>(previous_end),
                     element.alignment);
  }
  const std::size_t end = static_cast<std::size_t>(end_value);
  if (end < start || end > S) return Reader();
  return Reader(data_.slice(start, end - start), element);
}

// ---------------------------------------------------------------------------
// TupleReader: one linear layout pass at construction, then O(1) member
// lookup through the precomputed per-member spans.
// ---------------------------------------------------------------------------

TupleReader::TupleReader(ByteSpan data, const Type& tuple_type)
    : data_(data), type_(&tuple_type), member_types_(tuple_type.children) {
  const std::size_t S = data_.size();
  spans_.reserve(member_types_.size());

  if (tuple_type.fixed) {
    std::size_t cursor = 0;
    for (const Type& member : member_types_) {
      const std::size_t start = align_up(cursor, member.alignment);
      const std::size_t end = start + member.fixed_size;
      if (end > S) {
        spans_.clear();
        return;
      }
      spans_.push_back({start, end});
      cursor = end;
    }
    resolved_ = true;
    return;
  }

  const unsigned w = offset_width_for_size(S);
  const std::size_t slot_count = tuple_type.static_frame_count();
  const std::uint64_t table_bytes =
      static_cast<std::uint64_t>(slot_count) * static_cast<std::uint64_t>(w);
  if (table_bytes > S) {
    spans_.clear();
    return;
  }
  std::vector<std::uint64_t> ends(slot_count);
  for (std::size_t j = 0; j < slot_count; ++j) {
    if (!data_.read_le(S - (j + 1) * w, w, ends[j])) {
      spans_.clear();
      return;
    }
  }

  std::size_t cursor = 0;
  std::size_t slot = 0;
  for (const Type& member : member_types_) {
    const std::size_t start = align_up(cursor, member.alignment);
    std::size_t end;
    if (member.fixed) {
      end = start + member.fixed_size;
    } else {
      if (slot >= ends.size()) {
        spans_.clear();
        return;
      }
      end = static_cast<std::size_t>(ends[slot++]);
    }
    if (end < start || end > S) {
      spans_.clear();
      return;
    }
    spans_.push_back({start, end});
    cursor = end;
  }
  resolved_ = true;
}

Reader TupleReader::at(std::size_t index) const {
  if (!resolved_ || index >= spans_.size()) return Reader();
  const MemberSpan& span = spans_[index];
  return Reader(data_.slice(span.start, span.end - span.start),
                member_types_[index]);
}

// ---------------------------------------------------------------------------
// VariantReader
// ---------------------------------------------------------------------------

VariantReader::VariantReader(ByteSpan data) : data_(data) {
  ErrorCode code = ErrorCode::Ok;
  std::string message;
  if (!split_variant(data_, signature_, body_, code, message)) return;
  ParseResult parsed = parse_type(signature_);
  if (!parsed.ok) return;
  inner_ = std::move(parsed.type);
  ok_ = true;
}

}  // namespace gv
