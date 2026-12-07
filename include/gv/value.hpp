#pragma once

#include "gv/type.hpp"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gv {

// ---------------------------------------------------------------------------
// Value: a dynamic, type-driven value tree used by the packer and by the
// materializing decoder.  Wire encoding is always driven by an explicit Type
// (so one std::string can encode as s/o/g depending on the signature).
// ---------------------------------------------------------------------------

enum class ValueKind {
  Bool,
  U8,
  I16,
  U16,
  I32,
  U32,
  I64,
  U64,
  Double,
  String,
  MaybeNone,
  MaybeSome,
  Array,
  Tuple,
  Dict,
  Variant
};

class Value {
 public:
  Value() : kind_(ValueKind::String) {}

  ValueKind kind() const noexcept { return kind_; }

  static Value boolean(bool v) { Value x(ValueKind::Bool); x.bool_ = v; return x; }
  static Value byte(std::uint8_t v) { Value x(ValueKind::U8); x.u8_ = v; return x; }
  static Value int16(std::int16_t v) { Value x(ValueKind::I16); x.i16_ = v; return x; }
  static Value uint16(std::uint16_t v) { Value x(ValueKind::U16); x.u16_ = v; return x; }
  static Value int32(std::int32_t v) { Value x(ValueKind::I32); x.i32_ = v; return x; }
  static Value uint32(std::uint32_t v) { Value x(ValueKind::U32); x.u32_ = v; return x; }
  static Value int64(std::int64_t v) { Value x(ValueKind::I64); x.i64_ = v; return x; }
  static Value uint64(std::uint64_t v) { Value x(ValueKind::U64); x.u64_ = v; return x; }
  static Value double_(double v) { Value x(ValueKind::Double); x.d_ = v; return x; }
  static Value string(std::string v) {
    Value x(ValueKind::String); x.str_ = std::move(v); return x;
  }
  static Value string(const char* v) {
    Value x(ValueKind::String); x.str_ = v; return x;
  }

  static Value maybe_none() { return Value(ValueKind::MaybeNone); }
  static Value maybe_some(Value inner) {
    Value x(ValueKind::MaybeSome);
    x.children_.push_back(std::move(inner));
    return x;
  }

  static Value array(std::vector<Value> elements) {
    Value x(ValueKind::Array);
    x.children_ = std::move(elements);
    return x;
  }
  static Value tuple(std::vector<Value> members) {
    Value x(ValueKind::Tuple);
    x.children_ = std::move(members);
    return x;
  }
  static Value dict(std::vector<std::pair<Value, Value>> entries) {
    Value x(ValueKind::Dict);
    x.entries_ = std::move(entries);
    return x;
  }
  static Value dict_entry(Value key, Value value) {
    return dict(std::vector<std::pair<Value, Value>>{
        {std::move(key), std::move(value)}});
  }
  static Value variant(std::string inner_signature, Value inner) {
    Value x(ValueKind::Variant);
    x.variant_sig_ = std::move(inner_signature);
    x.children_.push_back(std::move(inner));
    return x;
  }

  bool as_bool() const { require(ValueKind::Bool); return bool_; }
  std::uint8_t as_u8() const { require(ValueKind::U8); return u8_; }
  std::int16_t as_i16() const { require(ValueKind::I16); return i16_; }
  std::uint16_t as_u16() const { require(ValueKind::U16); return u16_; }
  std::int32_t as_i32() const { require(ValueKind::I32); return i32_; }
  std::uint32_t as_u32() const { require(ValueKind::U32); return u32_; }
  std::int64_t as_i64() const { require(ValueKind::I64); return i64_; }
  std::uint64_t as_u64() const { require(ValueKind::U64); return u64_; }
  double as_double() const { require(ValueKind::Double); return d_; }
  const std::string& as_string() const {
    require(ValueKind::String);
    return str_;
  }

  const std::vector<Value>& as_array() const {
    require(ValueKind::Array);
    return children_;
  }
  const std::vector<Value>& as_tuple() const {
    require(ValueKind::Tuple);
    return children_;
  }
  const std::vector<std::pair<Value, Value>>& as_dict() const {
    require(ValueKind::Dict);
    return entries_;
  }

  bool maybe_is_none() const { return kind_ == ValueKind::MaybeNone; }
  const Value& maybe_value() const {
    require(ValueKind::MaybeSome);
    return children_.front();
  }

  const std::string& variant_signature() const {
    require(ValueKind::Variant);
    return variant_sig_;
  }
  const Value& variant_value() const {
    require(ValueKind::Variant);
    return children_.front();
  }

  // Structural equality (used by round-trip tests).
  bool operator==(const Value& other) const;
  bool operator!=(const Value& other) const { return !(*this == other); }

 private:
  explicit Value(ValueKind kind) noexcept : kind_(kind) {}
  void require(ValueKind expected) const {
    if (kind_ != expected) throw std::runtime_error("gv::Value: wrong value kind");
  }

  ValueKind kind_;
  bool bool_ = false;
  std::uint8_t u8_ = 0;
  std::int16_t i16_ = 0;
  std::uint16_t u16_ = 0;
  std::int32_t i32_ = 0;
  std::uint32_t u32_ = 0;
  std::int64_t i64_ = 0;
  std::uint64_t u64_ = 0;
  double d_ = 0.0;
  std::string str_;
  std::string variant_sig_;
  std::vector<Value> children_;
  std::vector<std::pair<Value, Value>> entries_;
};

// ---------------------------------------------------------------------------
// Packer
// ---------------------------------------------------------------------------

class PackError : public std::runtime_error {
 public:
  explicit PackError(const std::string& message) : std::runtime_error(message) {}
};

struct PackResult {
  bool ok = false;
  std::vector<std::uint8_t> bytes;
  std::string error;
};

// Encode `value` according to the already-parsed `type`.  Throws PackError on
// value/type mismatch or unsupported size.
std::vector<std::uint8_t> pack_value(const Value& value, const Type& type);

// Parse `signature` and pack.  Returns a PackResult instead of throwing for
// signature errors.
PackResult pack_signature(const std::string& signature, const Value& value);

// Convenience: pack with a signature string, throwing on any error.
std::vector<std::uint8_t> pack(const std::string& signature,
                               const Value& value);

// ---------------------------------------------------------------------------
// Decoder (materializing; runs strict normal-form validation first)
// ---------------------------------------------------------------------------

struct ValidateOptions {
  std::size_t max_variant_depth = kDefaultMaxVariantDepth;
  std::size_t max_recursion_depth = kDefaultMaxRecursionDepth;
  bool strict_utf8 = true;
  bool strict_object_path = true;
};

struct ValidationReport {
  bool ok = false;
  ErrorCode code = ErrorCode::Ok;
  std::string message;
  std::string path;  // e.g. "root/a[3]/(1)/v"
};

ValidationReport validate(ByteSpan data, const Type& type,
                         const ValidateOptions& options = {});
ValidationReport validate(ByteSpan data, std::string_view signature,
                          const ValidateOptions& options = {});

struct DecodeResult {
  bool ok = false;
  ErrorCode code = ErrorCode::Ok;
  std::string message;
  std::string path;
  Value value;
};

// Strictly validate and materialize a Value tree.  On failure `ok == false`
// and the error code describes the first rejected constraint.
DecodeResult decode_value(ByteSpan data, const Type& type,
                          const ValidateOptions& options = {});
DecodeResult decode_value(ByteSpan data, std::string_view signature,
                          const ValidateOptions& options = {});

}  // namespace gv
