#include "gv/value.hpp"
#include "gv/reader.hpp"
#include "gv_internal.hpp"

#include <cstring>
#include <limits>
#include <sstream>

namespace gv {

// ---------------------------------------------------------------------------
// Value equality
// ---------------------------------------------------------------------------

bool Value::operator==(const Value& other) const {
  if (kind_ != other.kind_) return false;
  switch (kind_) {
    case ValueKind::Bool: return bool_ == other.bool_;
    case ValueKind::U8: return u8_ == other.u8_;
    case ValueKind::I16: return i16_ == other.i16_;
    case ValueKind::U16: return u16_ == other.u16_;
    case ValueKind::I32: return i32_ == other.i32_;
    case ValueKind::U32: return u32_ == other.u32_;
    case ValueKind::I64: return i64_ == other.i64_;
    case ValueKind::U64: return u64_ == other.u64_;
    case ValueKind::Double: {
      // Bit-exact comparison so NaNs round-trip identity-wise.
      std::uint64_t a = 0, b = 0;
      std::memcpy(&a, &d_, sizeof(a));
      std::memcpy(&b, &other.d_, sizeof(b));
      return a == b;
    }
    case ValueKind::String: return str_ == other.str_;
    case ValueKind::MaybeNone: return true;
    case ValueKind::MaybeSome:
    case ValueKind::Array:
    case ValueKind::Tuple:
    case ValueKind::Variant: {
      if (children_.size() != other.children_.size()) return false;
      for (std::size_t i = 0; i < children_.size(); ++i) {
        if (!(children_[i] == other.children_[i])) return false;
      }
      if (kind_ == ValueKind::Variant) return variant_sig_ == other.variant_sig_;
      return true;
    }
    case ValueKind::Dict: {
      if (entries_.size() != other.entries_.size()) return false;
      for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (!(entries_[i].first == other.entries_[i].first) ||
            !(entries_[i].second == other.entries_[i].second)) {
          return false;
        }
      }
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// Packer
// ---------------------------------------------------------------------------

namespace {

class PackBuffer {
 public:
  void align_to(std::size_t alignment) {
    append_zero_padding(bytes_, alignment);
  }
  void append(const std::uint8_t* data, std::size_t size) {
    bytes_.insert(bytes_.end(), data, data + size);
  }
  void append_byte(std::uint8_t value) { bytes_.push_back(value); }
  void append_le(std::uint64_t value, unsigned width) {
    write_le(bytes_, value, width);
  }
  std::size_t size() const { return bytes_.size(); }
  std::vector<std::uint8_t>& bytes() { return bytes_; }
  const std::vector<std::uint8_t>& bytes() const { return bytes_; }
  std::vector<std::uint8_t> take() { return std::move(bytes_); }

 private:
  std::vector<std::uint8_t> bytes_;
};

[[noreturn]] void pack_mismatch(const Type& type, ValueKind actual) {
  std::ostringstream oss;
  oss << "gv::pack: value kind " << static_cast<int>(actual)
      << " does not match type " << type.to_string()
      << " (" << type_kind_name(type.kind) << ")";
  throw PackError(oss.str());
}

void append_reverse_frame_table(PackBuffer& out, const PackBuffer& body,
                                const std::vector<std::uint64_t>& ends);

void check_kind(const Value& value, TypeKind expected, const Type& type) {
  ValueKind actual = value.kind();
  bool ok = false;
  switch (expected) {
    case TypeKind::Bool: ok = actual == ValueKind::Bool; break;
    case TypeKind::Byte: ok = actual == ValueKind::U8; break;
    case TypeKind::Int16: ok = actual == ValueKind::I16; break;
    case TypeKind::UInt16: ok = actual == ValueKind::U16; break;
    case TypeKind::Int32: ok = actual == ValueKind::I32; break;
    case TypeKind::UInt32: ok = actual == ValueKind::U32; break;
    case TypeKind::Int64: ok = actual == ValueKind::I64; break;
    case TypeKind::UInt64: ok = actual == ValueKind::U64; break;
    case TypeKind::Double: ok = actual == ValueKind::Double; break;
    case TypeKind::String:
    case TypeKind::ObjectPath:
    case TypeKind::Signature:
      ok = actual == ValueKind::String;
      break;
    default:
      ok = true;
      break;
  }
  if (!ok) pack_mismatch(type, actual);
}

void encode_value(PackBuffer& out, const Value& value, const Type& type,
                  int depth) {
  if (static_cast<std::size_t>(depth) > kDefaultMaxRecursionDepth) {
    throw PackError("gv::pack: structural nesting depth limit exceeded");
  }

  // Every encoded value starts at its natural alignment relative to the
  // current container origin; the emitted padding bytes are zero.
  out.align_to(type.alignment);

  switch (type.kind) {
    case TypeKind::Bool:
      check_kind(value, type.kind, type);
      out.append_byte(value.as_bool() ? 1 : 0);
      return;
    case TypeKind::Byte:
      check_kind(value, type.kind, type);
      out.append_byte(value.as_u8());
      return;
    case TypeKind::Int16:
      check_kind(value, type.kind, type);
      out.append_le(static_cast<std::uint16_t>(value.as_i16()), 2);
      return;
    case TypeKind::UInt16:
      check_kind(value, type.kind, type);
      out.append_le(value.as_u16(), 2);
      return;
    case TypeKind::Int32:
      check_kind(value, type.kind, type);
      out.append_le(static_cast<std::uint32_t>(value.as_i32()), 4);
      return;
    case TypeKind::UInt32:
      check_kind(value, type.kind, type);
      out.append_le(value.as_u32(), 4);
      return;
    case TypeKind::Int64:
      check_kind(value, type.kind, type);
      out.append_le(static_cast<std::uint64_t>(value.as_i64()), 8);
      return;
    case TypeKind::UInt64:
      check_kind(value, type.kind, type);
      out.append_le(value.as_u64(), 8);
      return;
    case TypeKind::Double: {
      check_kind(value, type.kind, type);
      const double d = value.as_double();
      std::uint64_t bits = 0;
      std::memcpy(&bits, &d, sizeof(bits));
      out.append_le(bits, 8);
      return;
    }
    case TypeKind::String:
    case TypeKind::ObjectPath:
    case TypeKind::Signature: {
      check_kind(value, type.kind, type);
      const std::string& text = value.as_string();
      out.append(reinterpret_cast<const std::uint8_t*>(text.data()),
                 text.size());
      out.append_byte(0);  // terminating NUL
      return;
    }
    case TypeKind::Variant: {
      if (value.kind() != ValueKind::Variant) pack_mismatch(type, value.kind());
      const std::string& sig = value.variant_signature();
      ParseResult parsed = parse_type(sig);
      if (!parsed.ok) {
        throw PackError("gv::pack: variant has invalid inner signature '" +
                        sig + "': " + parsed.error);
      }
      PackBuffer body;
      encode_value(body, value.variant_value(), parsed.type, depth + 1);
      out.append(body.bytes().data(), body.size());
      out.append_byte(0);  // separator NUL between body and signature
      out.append(reinterpret_cast<const std::uint8_t*>(sig.data()),
                 sig.size());
      return;
    }
    case TypeKind::Maybe: {
      if (value.kind() == ValueKind::MaybeNone) {
        // Nothing: zero body bytes (the leading alignment padding above is
        // still emitted and validated as part of the enclosing layout).
        return;
      }
      if (value.kind() != ValueKind::MaybeSome) pack_mismatch(type, value.kind());
      encode_value(out, value.maybe_value(), type.child(), depth + 1);
      return;
    }
    case TypeKind::Array: {
      if (value.kind() != ValueKind::Array) pack_mismatch(type, value.kind());
      const std::vector<Value>& elements = value.as_array();
      const Type& element = type.child();
      if (element.fixed) {
        for (const Value& element_value : elements) {
          encode_value(out, element_value, element, depth + 1);
        }
        return;
      }
      PackBuffer body;
      std::vector<std::uint64_t> ends;
      ends.reserve(elements.size());
      for (const Value& element_value : elements) {
        encode_value(body, element_value, element, depth + 1);
        ends.push_back(static_cast<std::uint64_t>(body.size()));
      }
      append_reverse_frame_table(out, body, ends);
      return;
    }
    case TypeKind::Tuple: {
      if (value.kind() != ValueKind::Tuple) pack_mismatch(type, value.kind());
      const std::vector<Value>& members = value.as_tuple();
      if (members.size() != type.children.size()) {
        throw PackError("gv::pack: tuple value arity does not match signature " +
                         type.to_string());
      }
      if (type.children.empty()) {
        out.append_byte(0);  // canonical unit "()" byte
        return;
      }
      if (type.fixed) {
        for (std::size_t i = 0; i < members.size(); ++i) {
          encode_value(out, members[i], type.children[i], depth + 1);
        }
        out.align_to(type.alignment);  // trailing tuple padding to alignment
        return;
      }
      PackBuffer body;
      std::vector<std::uint64_t> ends;
      for (std::size_t i = 0; i < members.size(); ++i) {
        const Type& member_type = type.children[i];
        encode_value(body, members[i], member_type, depth + 1);
        if (!member_type.fixed) {
          ends.push_back(static_cast<std::uint64_t>(body.size()));
        }
      }
      append_reverse_frame_table(out, body, ends);
      return;
    }
    case TypeKind::DictEntry: {
      if (value.kind() != ValueKind::Dict || value.as_dict().size() != 1) {
        throw PackError("gv::pack: dict entry requires a single {K,V} value");
      }
      const Value& key_value = value.as_dict()[0].first;
      const Value& value_value = value.as_dict()[0].second;
      if (type.fixed) {
        encode_value(out, key_value, type.key(), depth + 1);
        encode_value(out, value_value, type.value(), depth + 1);
        out.align_to(type.alignment);
        return;
      }
      PackBuffer body;
      std::vector<std::uint64_t> ends;
      encode_value(body, key_value, type.key(), depth + 1);
      if (!type.key().fixed) ends.push_back(body.size());
      encode_value(body, value_value, type.value(), depth + 1);
      if (!type.value().fixed) ends.push_back(body.size());
      append_reverse_frame_table(out, body, ends);
      return;
    }
  }
  throw PackError("gv::pack: unsupported type kind");
}

// Append the member region followed by the reverse-order adaptive frame
// offset table.  `ends` holds logical end offsets E_0..E_{k-1}; the table
// bytes are E_{k-1} .. E_0, each encoded in the minimal canonical width.
void append_reverse_frame_table(PackBuffer& out, const PackBuffer& body,
                                const std::vector<std::uint64_t>& ends) {
  const std::uint64_t body_size = body.size();
  const std::uint64_t count = ends.size();
  unsigned width = choose_frame_width(body_size, count);
  if (width == 0) throw PackError("gv::pack: frame table size overflow");
  for (std::uint64_t end : ends) {
    if (end > max_offset_value(width)) {
      throw PackError("gv::pack: frame offset exceeds chosen width");
    }
  }
  out.append(body.bytes().data(), body.size());
  for (auto it = ends.rbegin(); it != ends.rend(); ++it) {
    out.append_le(*it, width);
  }
}

Value materialize(const Reader& reader) {
  const Type& type = reader.type();
  switch (type.kind) {
    case TypeKind::Bool: {
      bool v = false;
      if (!reader.read_bool(v)) throw PackError("decode: truncated bool");
      return Value::boolean(v);
    }
    case TypeKind::Byte: {
      std::uint8_t v = 0;
      if (!reader.read_u8(v)) throw PackError("decode: truncated byte");
      return Value::byte(v);
    }
    case TypeKind::Int16: {
      std::int16_t v = 0;
      if (!reader.read_i16(v)) throw PackError("decode: truncated int16");
      return Value::int16(v);
    }
    case TypeKind::UInt16: {
      std::uint16_t v = 0;
      if (!reader.read_u16(v)) throw PackError("decode: truncated uint16");
      return Value::uint16(v);
    }
    case TypeKind::Int32: {
      std::int32_t v = 0;
      if (!reader.read_i32(v)) throw PackError("decode: truncated int32");
      return Value::int32(v);
    }
    case TypeKind::UInt32: {
      std::uint32_t v = 0;
      if (!reader.read_u32(v)) throw PackError("decode: truncated uint32");
      return Value::uint32(v);
    }
    case TypeKind::Int64: {
      std::int64_t v = 0;
      if (!reader.read_i64(v)) throw PackError("decode: truncated int64");
      return Value::int64(v);
    }
    case TypeKind::UInt64: {
      std::uint64_t v = 0;
      if (!reader.read_u64(v)) throw PackError("decode: truncated uint64");
      return Value::uint64(v);
    }
    case TypeKind::Double: {
      double v = 0.0;
      if (!reader.read_double(v)) throw PackError("decode: truncated double");
      return Value::double_(v);
    }
    case TypeKind::String:
    case TypeKind::ObjectPath:
    case TypeKind::Signature:
      return Value::string(std::string(reader.read_string()));
    case TypeKind::Maybe: {
      MaybeReader maybe = reader.maybe();
      if (maybe.is_none()) return Value::maybe_none();
      return Value::maybe_some(materialize(maybe.value()));
    }
    case TypeKind::Array: {
      ArrayReader array = reader.array();
      if (!array.ok()) throw PackError("decode: invalid array frame");
      std::vector<Value> elements;
      elements.reserve(array.size());
      for (std::size_t i = 0; i < array.size(); ++i) {
        Reader child = array.at(i);
        if (!child.has_type()) throw PackError("decode: array index out of range");
        elements.push_back(materialize(child));
      }
      return Value::array(std::move(elements));
    }
    case TypeKind::Tuple: {
      TupleReader tuple = reader.tuple();
      if (!tuple.ok()) throw PackError("decode: invalid tuple frame");
      std::vector<Value> members;
      members.reserve(tuple.size());
      for (std::size_t i = 0; i < tuple.size(); ++i) {
        Reader child = tuple.at(i);
        if (!child.has_type()) throw PackError("decode: tuple index out of range");
        members.push_back(materialize(child));
      }
      return Value::tuple(std::move(members));
    }
    case TypeKind::DictEntry: {
      TupleReader entry = reader.tuple();
      if (!entry.ok() || entry.size() != 2) {
        throw PackError("decode: invalid dict entry frame");
      }
      Value key = materialize(entry.at(0));
      Value value = materialize(entry.at(1));
      return Value::dict(std::vector<std::pair<Value, Value>>{
          {std::move(key), std::move(value)}});
    }
    case TypeKind::Variant: {
      VariantReader variant = reader.variant();
      if (!variant.ok()) throw PackError("decode: invalid variant");
      Value inner = materialize(variant.value());
      return Value::variant(std::string(variant.signature()), std::move(inner));
    }
  }
  throw PackError("decode: unsupported type");
}

}  // namespace

std::vector<std::uint8_t> pack_value(const Value& value, const Type& type) {
  PackBuffer out;
  encode_value(out, value, type, 0);
  return out.take();
}

PackResult pack_signature(const std::string& signature, const Value& value) {
  PackResult result;
  ParseResult parsed = parse_type(signature);
  if (!parsed.ok) {
    result.error = parsed.error;
    return result;
  }
  try {
    result.bytes = pack_value(value, parsed.type);
    result.ok = true;
  } catch (const PackError& e) {
    result.error = e.what();
  }
  return result;
}

std::vector<std::uint8_t> pack(const std::string& signature,
                              const Value& value) {
  ParseResult parsed = parse_type(signature);
  if (!parsed.ok) throw PackError(parsed.error);
  return pack_value(value, parsed.type);
}

DecodeResult decode_value(ByteSpan data, const Type& type,
                         const ValidateOptions& options) {
  DecodeResult result;
  ValidationReport report = validate(data, type, options);
  if (!report.ok) {
    result.ok = false;
    result.code = report.code;
    result.message = report.message;
    result.path = report.path;
    return result;
  }
  try {
    Reader root(data, type);
    result.value = materialize(root);
    result.ok = true;
  } catch (const std::exception& e) {
    result.ok = false;
    result.code = ErrorCode::Internal;
    result.message = e.what();
  }
  return result;
}

DecodeResult decode_value(ByteSpan data, std::string_view signature,
                         const ValidateOptions& options) {
  ParseResult parsed = parse_type(signature);
  if (!parsed.ok) {
    DecodeResult result;
    result.code = ErrorCode::BadSignature;
    result.message = parsed.error;
    return result;
  }
  return decode_value(data, parsed.type, options);
}

}  // namespace gv
