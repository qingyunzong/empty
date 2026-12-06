#include "titan/blob_index.h"

#include <cstdio>
#include <utility>

#include "titan/coding.h"
#include "titan/crc32c.h"

namespace titan {
namespace {

constexpr unsigned char kBlobIndexVersion = 1;
constexpr std::size_t kBlobIndexCrcOffset = 25;  // 1 version + 3 * 8 fields

}  // namespace

std::string BlobIndex::Encode() const {
  std::string bytes(kBlobIndexEncodedSize, '\0');
  auto* dst = bytes.data();
  dst[0] = static_cast<char>(kBlobIndexVersion);
  coding::PutFixed64LE(dst + 1, file_number);
  coding::PutFixed64LE(dst + 9, offset);
  coding::PutFixed64LE(dst + 17, size);
  const uint32_t crc = Crc32C::Compute(bytes.data(), kBlobIndexCrcOffset);
  coding::PutFixed32LE(dst + kBlobIndexCrcOffset, crc);
  return bytes;
}

Status BlobIndex::Decode(std::string_view bytes, BlobIndex* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("BlobIndex::Decode: null output");
  }
  if (bytes.size() != kBlobIndexEncodedSize) {
    return Status::Corruption("BlobIndex decode: bad encoded length " +
                              std::to_string(bytes.size()));
  }
  const auto* src = bytes.data();
  if (static_cast<unsigned char>(src[0]) != kBlobIndexVersion) {
    return Status::Corruption("BlobIndex decode: unsupported version");
  }
  const uint32_t expected_crc =
      coding::GetFixed32LE(src + kBlobIndexCrcOffset);
  const uint32_t actual_crc = Crc32C::Compute(src, kBlobIndexCrcOffset);
  if (expected_crc != actual_crc) {
    return Status::Corruption("BlobIndex decode: CRC32C mismatch");
  }
  out->file_number = coding::GetFixed64LE(src + 1);
  out->offset = coding::GetFixed64LE(src + 9);
  out->size = coding::GetFixed64LE(src + 17);
  if (out->size < 12U) {
    return Status::Corruption("BlobIndex decode: record size too small");
  }
  return Status::OK();
}

std::string BlobIndex::DebugString() const {
  char buffer[160];
  std::snprintf(buffer, sizeof(buffer),
                "BlobIndex(file=%llu, offset=%llu, size=%llu)",
                static_cast<unsigned long long>(file_number),
                static_cast<unsigned long long>(offset),
                static_cast<unsigned long long>(size));
  return std::string(buffer);
}

std::string EncodeInlineValue(std::string_view value) {
  std::string encoded;
  encoded.reserve(value.size() + 1U);
  encoded.push_back(static_cast<char>(LsmValueTag::kInline));
  encoded.append(value.data(), value.size());
  return encoded;
}

std::string EncodeBlobValue(const BlobIndex& index) {
  std::string encoded;
  encoded.reserve(kBlobIndexEncodedSize + 1U);
  encoded.push_back(static_cast<char>(LsmValueTag::kBlobIndex));
  encoded.append(index.Encode());
  return encoded;
}

Status DecodeLsmValue(std::string_view encoded, bool* is_blob,
                      std::string* inline_value, BlobIndex* index) {
  if (is_blob == nullptr || inline_value == nullptr || index == nullptr) {
    return Status::InvalidArgument("DecodeLsmValue: null output");
  }
  if (encoded.empty()) {
    return Status::Corruption("DecodeLsmValue: empty encoded value");
  }
  const auto tag = static_cast<LsmValueTag>(
      static_cast<unsigned char>(encoded.front()));
  const std::string_view payload = encoded.substr(1);
  switch (tag) {
    case LsmValueTag::kInline:
      *is_blob = false;
      inline_value->assign(payload.data(), payload.size());
      return Status::OK();
    case LsmValueTag::kBlobIndex: {
      *is_blob = true;
      return BlobIndex::Decode(payload, index);
    }
  }
  return Status::Corruption("DecodeLsmValue: unknown value tag");
}

}  // namespace titan
