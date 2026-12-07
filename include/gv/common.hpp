#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace gv {

// ---------------------------------------------------------------------------
// Limits / policy constants
// ---------------------------------------------------------------------------

inline constexpr std::size_t kMaxSignatureLength = 4096;
inline constexpr int kMaxSignatureDepth = 128;
inline constexpr std::size_t kDefaultMaxVariantDepth = 32;
inline constexpr std::size_t kDefaultMaxRecursionDepth = 256;

// Maximum supported framing offset width (the format may use 1/2/4/8 bytes).
inline constexpr unsigned kMaxOffsetWidth = 8;

// Canonical framing-offset width for a container whose total serialized byte
// count is `total_bytes`.  This is the rule mandated by the wire dialect:
//   <= 255            -> 1 byte
//   <= 65535          -> 2 bytes
//   <= 2^32 - 1       -> 4 bytes
//   otherwise         -> 8 bytes
// The width is the smallest power-of-two width that can reference every byte
// boundary of the container.
constexpr unsigned offset_width_for_size(std::uint64_t total_bytes) noexcept {
  if (total_bytes <= 0xFFULL) return 1;
  if (total_bytes <= 0xFFFFULL) return 2;
  if (total_bytes <= 0xFFFFFFFFULL) return 4;
  return 8;
}

// Largest boundary value representable by an offset of the given width.
constexpr std::uint64_t max_offset_value(unsigned width) noexcept {
  switch (width) {
    case 1: return 0xFFULL;
    case 2: return 0xFFFFULL;
    case 4: return 0xFFFFFFFFULL;
    default: return UINT64_MAX;
  }
}

// Trial-and-error width selection used by the packer (GVariant spec style):
// given the size `body_size` of the member region and `frame_count` framed
// members, find the smallest width w in {1,2,4,8} such that the resulting
// total size S = body_size + frame_count*w is exactly covered by w.
// Returns 0 if the arithmetic cannot fit in 64 bits.
constexpr unsigned choose_frame_width(std::uint64_t body_size,
                                   std::uint64_t frame_count) noexcept {
  const unsigned widths[4] = {1, 2, 4, 8};
  for (unsigned w : widths) {
    if (frame_count > UINT64_MAX / w) return 0;
    const std::uint64_t table_bytes = frame_count * w;
    if (body_size > UINT64_MAX - table_bytes) return 0;
    const std::uint64_t total = body_size + table_bytes;
    if (offset_width_for_size(total) == w) return w;
  }
  return 0;
}

// Round `offset` up to the next multiple of `alignment` (alignment is a power
// of two, <= 8 for this format).
constexpr std::size_t align_up(std::size_t offset, std::size_t alignment) noexcept {
  return (offset + alignment - 1) & ~(alignment - 1);
}

// ---------------------------------------------------------------------------
// Error codes
// ---------------------------------------------------------------------------

enum class ErrorCode {
  Ok = 0,

  // Signature parsing / type composition.
  BadSignature,          // illegal or incomplete type signature
  SignatureTooLong,      // signature exceeds the length cap
  SignatureDepth,        // signature nesting exceeds the parser cap

  // Generic byte-slice bounds.
  Truncated,             // slice ends before a declared fixed read
  OutOfBounds,           // computed range escapes the slice

  // Alignment / padding.
  BadAlignmentPadding,   // a required padding byte is nonzero

  // Framing table.
  FrameTruncated,        // offset table itself does not fit
  FrameOutOfBounds,       // a frame offset points outside the member region
  FrameNonMonotonic,     // logical end offsets are not non-decreasing
  FrameAnchor,           // table geometry/anchor cannot be resolved
  FrameCount,            // element/member count inconsistent with the type
  WidthContradiction,    // tail offset width is not the minimal canonical one
  FixedArrayShape,       // fixed-width array size not divisible by stride

  // Scalar / string content.
  BadBoolean,            // boolean byte is neither 0 nor 1
  BadStringTerminator,   // s/o/g string missing its trailing NUL or has embedded NUL
  BadUtf8,               // s payload is not valid UTF-8
  BadObjectPath,         // o payload is not a syntactically valid object path
  BadSignatureContent,   // g payload is not a valid type signature

  // Variant (v).
  VariantSplit,          // cannot locate separator NUL + inner signature
  VariantDepth,          // nested variant depth exceeds the configured limit
  RecursionDepth,        // structural nesting exceeds the configured limit

  // Packing / decoding.
  TypeMismatch,          // Value tree does not match the requested Type
  PackLimit,             // value too large for the supported offset widths
  Internal
};

inline const char* error_code_name(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::Ok: return "Ok";
    case ErrorCode::BadSignature: return "BadSignature";
    case ErrorCode::SignatureTooLong: return "SignatureTooLong";
    case ErrorCode::SignatureDepth: return "SignatureDepth";
    case ErrorCode::Truncated: return "Truncated";
    case ErrorCode::OutOfBounds: return "OutOfBounds";
    case ErrorCode::BadAlignmentPadding: return "BadAlignmentPadding";
    case ErrorCode::FrameTruncated: return "FrameTruncated";
    case ErrorCode::FrameOutOfBounds: return "FrameOutOfBounds";
    case ErrorCode::FrameNonMonotonic: return "FrameNonMonotonic";
    case ErrorCode::FrameAnchor: return "FrameAnchor";
    case ErrorCode::FrameCount: return "FrameCount";
    case ErrorCode::WidthContradiction: return "WidthContradiction";
    case ErrorCode::FixedArrayShape: return "FixedArrayShape";
    case ErrorCode::BadBoolean: return "BadBoolean";
    case ErrorCode::BadStringTerminator: return "BadStringTerminator";
    case ErrorCode::BadUtf8: return "BadUtf8";
    case ErrorCode::BadObjectPath: return "BadObjectPath";
    case ErrorCode::BadSignatureContent: return "BadSignatureContent";
    case ErrorCode::VariantSplit: return "VariantSplit";
    case ErrorCode::VariantDepth: return "VariantDepth";
    case ErrorCode::RecursionDepth: return "RecursionDepth";
    case ErrorCode::TypeMismatch: return "TypeMismatch";
    case ErrorCode::PackLimit: return "PackLimit";
    case ErrorCode::Internal: return "Internal";
  }
  return "Unknown";
}

// ---------------------------------------------------------------------------
// ByteSpan: a non-owning, bounds-checked view over a byte buffer.
// All multi-byte integers are encoded/decoded little-endian (GVariant wire
// order); reads use memcpy so unaligned access is well-defined.
// ---------------------------------------------------------------------------

class ByteSpan {
 public:
  ByteSpan() noexcept : data_(nullptr), size_(0) {}
  ByteSpan(const std::uint8_t* data, std::size_t size) noexcept
      : data_(data), size_(size) {}
  ByteSpan(const std::vector<std::uint8_t>& bytes) noexcept
      : data_(bytes.data()), size_(bytes.size()) {}
  ByteSpan(std::string_view text) noexcept
      : data_(reinterpret_cast<const std::uint8_t*>(text.data())),
        size_(text.size()) {}
  ByteSpan(const std::string& text) noexcept
      : data_(reinterpret_cast<const std::uint8_t*>(text.data())),
        size_(text.size()) {}

  const std::uint8_t* data() const noexcept { return data_; }
  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

  std::uint8_t operator[](std::size_t index) const noexcept {
    return data_[index];
  }

  bool in_bounds(std::size_t offset, std::size_t length) const noexcept {
    return offset <= size_ && length <= size_ - offset;
  }

  ByteSpan slice(std::size_t offset, std::size_t length) const noexcept {
    return ByteSpan(data_ + offset, length);
  }
  ByteSpan slice_from(std::size_t offset) const noexcept {
    return ByteSpan(data_ + offset, size_ - offset);
  }

  bool read_u8(std::size_t offset, std::uint8_t& out) const noexcept {
    if (!in_bounds(offset, 1)) return false;
    out = data_[offset];
    return true;
  }

  // Reads an unsigned little-endian integer of `width` bytes (1,2,4,8).
  bool read_le(std::size_t offset, unsigned width,
               std::uint64_t& out) const noexcept {
    if (width == 0 || width > 8 || !in_bounds(offset, width)) return false;
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) {
      value |= static_cast<std::uint64_t>(data_[offset + i]) << (8 * i);
    }
    out = value;
    return true;
  }

  std::uint64_t read_le_unchecked(std::size_t offset,
                                 unsigned width) const noexcept {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) {
      value |= static_cast<std::uint64_t>(data_[offset + i]) << (8 * i);
    }
    return value;
  }

  std::string_view as_string_view() const noexcept {
    return std::string_view(reinterpret_cast<const char*>(data_), size_);
  }

  bool starts_with(std::uint8_t byte) const noexcept {
    return size_ > 0 && data_[0] == byte;
  }

 private:
  const std::uint8_t* data_;
  std::size_t size_;
};

// Append an unsigned little-endian integer of the given width.
inline void write_le(std::vector<std::uint8_t>& out, std::uint64_t value,
                     unsigned width) {
  for (unsigned i = 0; i < width; ++i) {
    out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu));
  }
}

inline void append_zero_padding(std::vector<std::uint8_t>& out,
                                std::size_t alignment) {
  const std::size_t target = align_up(out.size(), alignment);
  out.insert(out.end(), target - out.size(), 0);
}

// Decode a UTF-8 byte sequence. Returns true iff `bytes` is valid UTF-8.
// (Strict: rejects surrogates, overlong encodings and > U+10FFFF.)
bool is_valid_utf8(const std::uint8_t* data, std::size_t size) noexcept;
inline bool is_valid_utf8(ByteSpan span) noexcept {
  return is_valid_utf8(span.data(), span.size());
}

// Validate a D-Bus/GVariant object path (must start with '/', contain only
// the allowed characters and have no empty path segments).
bool is_valid_object_path(std::string_view path) noexcept;

// Format a byte span as a hex string (lowercase, space separated).
std::string to_hex(ByteSpan span);
std::string to_hex(const std::vector<std::uint8_t>& bytes);

}  // namespace gv
