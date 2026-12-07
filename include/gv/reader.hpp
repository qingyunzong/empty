#pragma once

#include "gv/type.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gv {

// ---------------------------------------------------------------------------
// Zero-copy read-only accessors.
//
// A Reader is a lightweight (span + type pointer) handle into a byte buffer
// owned by the caller.  Nothing is deserialized or copied: scalar reads are
// bounded little-endian memcpy-style reads, and container member lookup uses
// the reverse-order tail frame slots, so `ArrayReader::at(i)` and
// `TupleReader::at(i)` are O(1) indexed reads.  Callers processing untrusted
// input should run `gv::validate` first; the accessors themselves remain
// fully bounds-checked and never perform an out-of-bounds access.
// ---------------------------------------------------------------------------

class ArrayReader;
class TupleReader;
class MaybeReader;
class VariantReader;

class Reader {
 public:
  Reader() = default;
  Reader(ByteSpan data, const Type& type) : data_(data), type_(&type) {}

  ByteSpan span() const noexcept { return data_; }
  const Type& type() const noexcept { return *type_; }
  bool has_type() const noexcept { return type_ != nullptr; }

  bool read_bool(bool& out) const;
  bool read_u8(std::uint8_t& out) const;
  bool read_i16(std::int16_t& out) const;
  bool read_u16(std::uint16_t& out) const;
  bool read_i32(std::int32_t& out) const;
  bool read_u32(std::uint32_t& out) const;
  bool read_i64(std::int64_t& out) const;
  bool read_u64(std::uint64_t& out) const;
  bool read_double(double& out) const;

  // Returns the string content without its terminating NUL.  Returns an
  // empty view if the span is not a well-formed NUL-terminated string.
  std::string_view read_string() const;

  ArrayReader array() const;
  TupleReader tuple() const;  // works for Tuple and DictEntry
  MaybeReader maybe() const;
  VariantReader variant() const;

 private:
  ByteSpan data_;
  const Type* type_ = nullptr;
};

class ArrayReader {
 public:
  ArrayReader() = default;
  ArrayReader(ByteSpan data, const Type& element_type);

  // Number of elements.  For fixed element types this is span.size()/stride;
  // for variable elements it is resolved from the tail frame table.
  std::size_t size() const noexcept { return count_; }
  bool ok() const noexcept { return resolved_; }

  // O(1) indexed member read.  Returns a default-constructed Reader (with
  // no type) when `index` is out of range or the frame geometry is invalid.
  Reader at(std::size_t index) const;

  ByteSpan span() const noexcept { return data_; }
  const Type& element_type() const noexcept { return *element_; }

 private:
  ByteSpan data_;
  const Type* element_ = nullptr;
  bool variable_ = false;
  bool resolved_ = false;
  std::size_t count_ = 0;
  std::size_t fixed_stride_ = 0;
  unsigned width_ = 1;
};

class TupleReader {
 public:
  TupleReader() = default;
  TupleReader(ByteSpan data, const Type& tuple_type);

  std::size_t size() const noexcept { return spans_.size(); }
  bool ok() const noexcept { return resolved_; }

  // O(1) indexed member read by tuple/dict position.
  Reader at(std::size_t index) const;

  ByteSpan span() const noexcept { return data_; }
  const Type& tuple_type() const noexcept { return *type_; }

 private:
  struct MemberSpan {
    std::size_t start = 0;
    std::size_t end = 0;
  };
  ByteSpan data_;
  const Type* type_ = nullptr;
  std::vector<Type> member_types_;  // copies for lifetime safety
  std::vector<MemberSpan> spans_;
  bool resolved_ = false;
};

class MaybeReader {
 public:
  MaybeReader() = default;
  MaybeReader(ByteSpan data, const Type& child_type)
      : data_(data), child_(&child_type) {}

  // A `nothing` maybe serializes to an empty byte span.
  bool is_none() const noexcept { return data_.empty(); }
  Reader value() const { return Reader(data_, *child_); }

 private:
  ByteSpan data_;
  const Type* child_ = nullptr;
};

class VariantReader {
 public:
  VariantReader() = default;
  explicit VariantReader(ByteSpan data);

  bool ok() const noexcept { return ok_; }
  std::string_view signature() const noexcept { return signature_; }
  const Type& inner_type() const noexcept { return inner_; }
  Reader value() const { return Reader(body_, inner_); }

 private:
  ByteSpan data_;
  bool ok_ = false;
  std::string signature_;
  Type inner_;
  ByteSpan body_;
};

}  // namespace gv
