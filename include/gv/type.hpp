#pragma once

#include "gv/common.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gv {

// ---------------------------------------------------------------------------
// Type kind.  The ten mandated scalar letters are b y n q i u x t d s;
// o (object path) and g (signature) are additional GVariant string-like
// scalars supported for completeness.
// ---------------------------------------------------------------------------

enum class TypeKind : std::uint8_t {
  Bool,          // b  (u8, 1 byte, alignment 1)
  Byte,          // y  (u8, 1, 1)
  Int16,         // n  (i16 LE, 2, align 2)
  UInt16,        // q  (u16 LE, 2, align 2)
  Int32,         // i  (i32 LE, 4, align 4)
  UInt32,        // u  (u32 LE, 4, align 4)
  Int64,         // x  (i64 LE, 8, align 8)
  UInt64,        // t  (u64 LE, 8, align 8)
  Double,        // d  (f64 LE, 8, align 8)
  String,        // s  (NUL-terminated UTF-8, variable, align 1)
  ObjectPath,    // o  (NUL-terminated object path, variable, align 1)
  Signature,      // g  (NUL-terminated type signature, variable, align 1)
  Maybe,         // mT
  Array,         // aT
  Tuple,         // (T1T2...)
  DictEntry,     // {KV}
  Variant        // v
};

const char* type_kind_letter(TypeKind kind) noexcept;
const char* type_kind_name(TypeKind kind) noexcept;

// A parsed GVariant-style type signature.  The tree owns its canonical
// signature substring and child types.  `alignment` and `fixed_size` are
// derived exactly at composition time (see gv_type.cpp).
struct Type {
  TypeKind kind = TypeKind::String;
  std::string signature;  // canonical source spelling, e.g. "a{sv}"
  std::vector<Type> children;

  // Natural alignment in bytes: one of 1, 2, 4, 8.
  std::uint8_t alignment = 1;

  // Whether the type has a compile-time fixed serialized size.  Note that
  // mT is always treated as variable-length in this dialect: `nothing`
  // serializes to zero bytes while `some(T)` serializes as T.
  bool fixed = false;

  // Serialized size for fixed types.  Fixed tuples include trailing zero
  // padding so that the total size is a multiple of the tuple alignment
  // (this is what makes back-to-back fixed elements aligned).  The unit
  // type "()" is the GVariant exception: it is fixed with size 1 and one
  // canonical zero byte.
  std::size_t fixed_size = 0;

  // Maximum nesting depth of `v` nodes inside this type (0 if no variant).
  std::size_t variant_depth = 0;

  // Maximum structural nesting depth of the type tree.
  std::size_t tree_depth = 1;

  bool is_fixed() const noexcept { return fixed; }
  std::size_t align() const noexcept { return alignment; }
  std::size_t size() const noexcept { return fixed_size; }

  bool is_string_like() const noexcept {
    return kind == TypeKind::String || kind == TypeKind::ObjectPath ||
           kind == TypeKind::Signature;
  }

  const Type& child() const { return children.front(); }
  const Type& key() const { return children[0]; }
  const Type& value() const { return children[1]; }
  const std::vector<Type>& members() const { return children; }

  // True when the type introduces a framing offset table as a container
  // (variable array, or tuple/dict entry with at least one variable member).
  bool has_frame_table() const;

  // Number of framed (variable-length) slots carried by this container:
  //   - variable array: not statically known (returns 0 with `known=false`);
  //   - tuple/dict: count of members whose type is not fixed.
  std::size_t static_frame_count() const;

  std::string to_string() const;
};

struct ParseResult {
  bool ok = false;
  Type type;
  std::string error;
  std::size_t offset = 0;  // 1-based-ish source position of the error
};

// Parse exactly one complete type from `sig`; any trailing characters are an
// error (use parse_signature for a multi-type signature string such as the
// content of a `g` value).
ParseResult parse_type(std::string_view sig);

// Parse a sequence of complete types (a D-Bus/GVariant signature).  An empty
// string yields an empty vector and success.
bool parse_signature(std::string_view sig, std::vector<Type>& out,
                     std::string* error = nullptr,
                     std::size_t* error_offset = nullptr);

// Convenience predicate.
bool is_valid_type(std::string_view sig) noexcept;
bool is_valid_signature_string(std::string_view sig) noexcept;

// Scalar property tables (compile-time constexpr where useful).
constexpr std::size_t scalar_alignment(char letter) noexcept {
  switch (letter) {
    case 'n': case 'q': return 2;
    case 'i': case 'u': return 4;
    case 'x': case 't': case 'd': return 8;
    default: return 1;  // b, y, s, o, g, v and unknown
  }
}

constexpr std::size_t scalar_fixed_size(char letter) noexcept {
  switch (letter) {
    case 'b': case 'y': return 1;
    case 'n': case 'q': return 2;
    case 'i': case 'u': return 4;
    case 'x': case 't': case 'd': return 8;
    default: return 0;  // variable types
  }
}

constexpr bool is_scalar_letter(char c) noexcept {
  return c == 'b' || c == 'y' || c == 'n' || c == 'q' || c == 'i' ||
         c == 'u' || c == 'x' || c == 't' || c == 'd' || c == 's' ||
         c == 'o' || c == 'g';
}

constexpr bool is_signature_grammar_char(char c) noexcept {
  return is_scalar_letter(c) || c == 'm' || c == 'a' || c == 'v' ||
         c == '(' || c == ')' || c == '{' || c == '}';
}

}  // namespace gv
