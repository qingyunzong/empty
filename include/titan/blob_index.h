#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "titan/status.h"

namespace titan {

// Lightweight pointer stored inside the LSM value for a separated (large) value.
// The pointed-to record lives in an immutable BlobFile at [offset, offset+size).
struct BlobIndex {
  uint64_t file_number = 0;
  uint64_t offset = 0;  // Absolute byte offset of the record start.
  uint64_t size = 0;    // Total encoded record size in bytes (incl. record CRC).

  bool operator==(const BlobIndex& other) const {
    return file_number == other.file_number && offset == other.offset &&
           size == other.size;
  }
  bool operator!=(const BlobIndex& other) const { return !(*this == other); }

  // Versioned, CRC-protected fixed-width encoding (29 bytes).
  std::string Encode() const;
  static Status Decode(std::string_view bytes, BlobIndex* out);

  std::string DebugString() const;
};

// Tag prefix used in the LSM value to tell inline small values apart from
// separated BlobIndex pointers.
enum class LsmValueTag : unsigned char {
  kInline = 0x01,
  kBlobIndex = 0x02
};

inline constexpr std::size_t kBlobIndexEncodedSize = 29;

// Frame a user value for storage in the LSM: small values are stored inline,
// large values are replaced by a tag + encoded BlobIndex.
std::string EncodeInlineValue(std::string_view value);
std::string EncodeBlobValue(const BlobIndex& index);

// Decode an LSM-stored value. On success exactly one of inline_value / *index
// is populated depending on the tag.
Status DecodeLsmValue(std::string_view encoded, bool* is_blob,
                      std::string* inline_value, BlobIndex* index);

}  // namespace titan
