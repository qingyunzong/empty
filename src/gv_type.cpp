#include "gv/type.hpp"

#include <algorithm>

namespace gv {

const char* type_kind_letter(TypeKind kind) noexcept {
  switch (kind) {
    case TypeKind::Bool: return "b";
    case TypeKind::Byte: return "y";
    case TypeKind::Int16: return "n";
    case TypeKind::UInt16: return "q";
    case TypeKind::Int32: return "i";
    case TypeKind::UInt32: return "u";
    case TypeKind::Int64: return "x";
    case TypeKind::UInt64: return "t";
    case TypeKind::Double: return "d";
    case TypeKind::String: return "s";
    case TypeKind::ObjectPath: return "o";
    case TypeKind::Signature: return "g";
    case TypeKind::Maybe: return "m";
    case TypeKind::Array: return "a";
    case TypeKind::Tuple: return "()";
    case TypeKind::DictEntry: return "{}";
    case TypeKind::Variant: return "v";
  }
  return "?";
}

const char* type_kind_name(TypeKind kind) noexcept {
  switch (kind) {
    case TypeKind::Bool: return "boolean";
    case TypeKind::Byte: return "byte";
    case TypeKind::Int16: return "int16";
    case TypeKind::UInt16: return "uint16";
    case TypeKind::Int32: return "int32";
    case TypeKind::UInt32: return "uint32";
    case TypeKind::Int64: return "int64";
    case TypeKind::UInt64: return "uint64";
    case TypeKind::Double: return "double";
    case TypeKind::String: return "string";
    case TypeKind::ObjectPath: return "object_path";
    case TypeKind::Signature: return "signature";
    case TypeKind::Maybe: return "maybe";
    case TypeKind::Array: return "array";
    case TypeKind::Tuple: return "tuple";
    case TypeKind::DictEntry: return "dict_entry";
    case TypeKind::Variant: return "variant";
  }
  return "unknown";
}

bool Type::has_frame_table() const {
  switch (kind) {
    case TypeKind::Array:
      return !children.empty() && !children.front().fixed;
    case TypeKind::Tuple:
    case TypeKind::DictEntry:
      for (const Type& member : children) {
        if (!member.fixed) return true;
      }
      return false;
    default:
      return false;
  }
}

std::size_t Type::static_frame_count() const {
  std::size_t count = 0;
  if (kind == TypeKind::Tuple || kind == TypeKind::DictEntry) {
    for (const Type& member : children) {
      if (!member.fixed) ++count;
    }
  }
  return count;
}

std::string Type::to_string() const {
  switch (kind) {
    case TypeKind::Bool: return "b";
    case TypeKind::Byte: return "y";
    case TypeKind::Int16: return "n";
    case TypeKind::UInt16: return "q";
    case TypeKind::Int32: return "i";
    case TypeKind::UInt32: return "u";
    case TypeKind::Int64: return "x";
    case TypeKind::UInt64: return "t";
    case TypeKind::Double: return "d";
    case TypeKind::String: return "s";
    case TypeKind::ObjectPath: return "o";
    case TypeKind::Signature: return "g";
    case TypeKind::Variant: return "v";
    case TypeKind::Maybe: return "m" + children.front().to_string();
    case TypeKind::Array: return "a" + children.front().to_string();
    case TypeKind::Tuple: {
      std::string out = "(";
      for (const Type& member : children) out += member.to_string();
      out.push_back(')');
      return out;
    }
    case TypeKind::DictEntry:
      return "{" + children[0].to_string() + children[1].to_string() + "}";
  }
  return "?";
}

namespace {

TypeKind scalar_kind(char c) {
  switch (c) {
    case 'b': return TypeKind::Bool;
    case 'y': return TypeKind::Byte;
    case 'n': return TypeKind::Int16;
    case 'q': return TypeKind::UInt16;
    case 'i': return TypeKind::Int32;
    case 'u': return TypeKind::UInt32;
    case 'x': return TypeKind::Int64;
    case 't': return TypeKind::UInt64;
    case 'd': return TypeKind::Double;
    case 's': return TypeKind::String;
    case 'o': return TypeKind::ObjectPath;
    case 'g': return TypeKind::Signature;
    case 'v': return TypeKind::Variant;
    default: return TypeKind::String;  // unreachable for valid letters
  }
}

// Derive alignment/fixedness/size/depth for a freshly built node.
void finalize(Type& type) {
  switch (type.kind) {
    case TypeKind::Bool:
    case TypeKind::Byte:
      type.alignment = 1;
      type.fixed = true;
      type.fixed_size = 1;
      type.variant_depth = 0;
      type.tree_depth = 1;
      break;
    case TypeKind::Int16:
    case TypeKind::UInt16:
      type.alignment = 2;
      type.fixed = true;
      type.fixed_size = 2;
      type.variant_depth = 0;
      type.tree_depth = 1;
      break;
    case TypeKind::Int32:
    case TypeKind::UInt32:
      type.alignment = 4;
      type.fixed = true;
      type.fixed_size = 4;
      type.variant_depth = 0;
      type.tree_depth = 1;
      break;
    case TypeKind::Int64:
    case TypeKind::UInt64:
    case TypeKind::Double:
      type.alignment = 8;
      type.fixed = true;
      type.fixed_size = 8;
      type.variant_depth = 0;
      type.tree_depth = 1;
      break;
    case TypeKind::String:
    case TypeKind::ObjectPath:
    case TypeKind::Signature:
      type.alignment = 1;
      type.fixed = false;
      type.fixed_size = 0;
      type.variant_depth = 0;
      type.tree_depth = 1;
      break;
    case TypeKind::Variant:
      type.alignment = 1;
      type.fixed = false;
      type.fixed_size = 0;
      type.variant_depth = 1;
      type.tree_depth = 1;
      break;
    case TypeKind::Maybe:
    case TypeKind::Array: {
      const Type& child = type.children.front();
      type.alignment = child.alignment;
      // Arrays are never fixed-length as a type (element count is data).
      // Maybes vary between zero bytes (nothing) and the child encoding.
      type.fixed = false;
      type.fixed_size = 0;
      type.variant_depth = child.variant_depth;
      type.tree_depth = 1 + child.tree_depth;
      break;
    }
    case TypeKind::Tuple: {
      type.alignment = 1;
      std::size_t max_align = 1;
      std::size_t cursor = 0;
      bool all_fixed = true;
      std::size_t max_variant = 0;
      std::size_t max_tree = 1;
      for (const Type& member : type.children) {
        max_align = std::max<std::size_t>(max_align, member.alignment);
        max_variant = std::max(max_variant, member.variant_depth);
        max_tree = std::max(max_tree, member.tree_depth);
        if (!member.fixed) {
          all_fixed = false;
          continue;
        }
        cursor = align_up(cursor, member.alignment);
        cursor += member.fixed_size;
      }
      type.alignment = static_cast<std::uint8_t>(max_align);
      type.variant_depth = max_variant;
      type.tree_depth = 1 + max_tree;
      if (type.children.empty()) {
        // GVariant unit type "()" has one canonical zero byte.
        type.fixed = true;
        type.fixed_size = 1;
      } else if (all_fixed) {
        type.fixed = true;
        type.fixed_size = align_up(cursor, max_align);
      } else {
        type.fixed = false;
        type.fixed_size = 0;
      }
      break;
    }
    case TypeKind::DictEntry: {
      const Type& key = type.children[0];
      const Type& value = type.children[1];
      // Dict entry alignment is the key alignment.
      type.alignment = key.alignment;
      type.variant_depth = std::max(key.variant_depth, value.variant_depth);
      type.tree_depth = 1 + std::max(key.tree_depth, value.tree_depth);
      if (key.fixed && value.fixed) {
        std::size_t cursor = align_up(0, key.alignment) + key.fixed_size;
        cursor = align_up(cursor, value.alignment);
        cursor += value.fixed_size;
        type.fixed = true;
        type.fixed_size = align_up(cursor, type.alignment);
      } else {
        type.fixed = false;
        type.fixed_size = 0;
      }
      break;
    }
  }
  type.signature = type.to_string();
}

class SignatureParser {
 public:
  explicit SignatureParser(std::string_view input) : input_(input) {}

  ParseResult parse_one_root() {
    ParseResult result;
    if (input_.size() > kMaxSignatureLength) {
      result.error = "type signature exceeds maximum length";
      result.offset = input_.size();
      return result;
    }
    Type type;
    if (!parse_one(type, 0)) {
      result.error = error_;
      result.offset = error_offset_;
      return result;
    }
    if (pos_ != input_.size()) {
      return fail("unexpected trailing characters in single type", pos_);
    }
    result.ok = true;
    result.type = std::move(type);
    return result;
  }

  bool parse_sequence(std::vector<Type>& out, std::string* error,
                      std::size_t* error_offset) {
    if (input_.size() > kMaxSignatureLength) {
      if (error) *error = "type signature exceeds maximum length";
      if (error_offset) *error_offset = input_.size();
      return false;
    }
    while (pos_ < input_.size()) {
      Type type;
      if (!parse_one(type, 0)) {
        if (error) *error = error_;
        if (error_offset) *error_offset = error_offset_;
        return false;
      }
      out.push_back(std::move(type));
    }
    return true;
  }

 private:
  ParseResult fail(const std::string& message, std::size_t offset) {
    ParseResult result;
    result.ok = false;
    result.error = message;
    result.offset = offset;
    return result;
  }

  bool parse_one(Type& out, int depth) {
    if (depth > kMaxSignatureDepth) {
      error_ = "type signature nesting depth limit exceeded";
      error_offset_ = pos_;
      return false;
    }
    if (pos_ >= input_.size()) {
      error_ = "unexpected end of type signature";
      error_offset_ = pos_;
      return false;
    }
    const char c = input_[pos_++];

    if (is_scalar_letter(c) || c == 'v') {
      out.kind = scalar_kind(c);
      finalize(out);
      return true;
    }

    if (c == 'm' || c == 'a') {
      Type child;
      if (!parse_one(child, depth + 1)) return false;
      out.kind = (c == 'm') ? TypeKind::Maybe : TypeKind::Array;
      out.children.push_back(std::move(child));
      finalize(out);
      return true;
    }

    if (c == '(') {
      out.kind = TypeKind::Tuple;
      while (pos_ < input_.size() && input_[pos_] != ')') {
        Type member;
        if (!parse_one(member, depth + 1)) return false;
        out.children.push_back(std::move(member));
      }
      if (pos_ >= input_.size()) {
        error_ = "unterminated tuple: missing ')'";
        error_offset_ = pos_;
        return false;
      }
      ++pos_;  // consume ')'
      finalize(out);
      return true;
    }

    if (c == '{') {
      out.kind = TypeKind::DictEntry;
      Type key;
      Type value;
      if (!parse_one(key, depth + 1)) return false;
      if (pos_ >= input_.size() || input_[pos_] == '}') {
        error_ = "dict entry requires exactly two types {KV}";
        error_offset_ = pos_;
        return false;
      }
      if (!parse_one(value, depth + 1)) return false;
      if (pos_ >= input_.size() || input_[pos_] != '}') {
        error_ = "dict entry must contain exactly two types followed by '}'";
        error_offset_ = pos_;
        return false;
      }
      ++pos_;  // consume '}'
      out.children.push_back(std::move(key));
      out.children.push_back(std::move(value));
      finalize(out);
      return true;
    }

    error_ = std::string("invalid type signature character '") + c + "'";
    error_offset_ = pos_ - 1;
    return false;
  }

  std::string_view input_;
  std::size_t pos_ = 0;
  std::string error_;
  std::size_t error_offset_ = 0;
};

}  // namespace

ParseResult parse_type(std::string_view sig) {
  SignatureParser parser(sig);
  return parser.parse_one_root();
}

bool parse_signature(std::string_view sig, std::vector<Type>& out,
                    std::string* error, std::size_t* error_offset) {
  SignatureParser parser(sig);
  return parser.parse_sequence(out, error, error_offset);
}

bool is_valid_type(std::string_view sig) noexcept {
  return parse_type(sig).ok;
}

bool is_valid_signature_string(std::string_view sig) noexcept {
  std::vector<Type> types;
  return parse_signature(sig, types, nullptr, nullptr);
}

}  // namespace gv
