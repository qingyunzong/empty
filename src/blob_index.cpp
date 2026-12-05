#include "mini_blobdb/blobdb.hpp"

#include "coding.hpp"

namespace mini_blobdb {

namespace {

constexpr std::uint8_t kEncodingVersion = 1;

void AppendBlobFields(std::string* dst, const BlobIndex& index) {
  AppendFixed64(dst, index.blob_file_number);
  AppendFixed64(dst, index.offset);
  AppendFixed64(dst, index.size);
  AppendFixed32(dst, index.crc);
  AppendFixed8(dst, static_cast<std::uint8_t>(index.compression));
  AppendFixed64(dst, index.expiration);
}

}  // namespace

std::string Status::ToString() const {
  const char* name = "OK";
  switch (code_) {
    case StatusCode::kOk:
      name = "OK";
      break;
    case StatusCode::kNotFound:
      name = "NotFound";
      break;
    case StatusCode::kCorruption:
      name = "Corruption";
      break;
    case StatusCode::kInvalidArgument:
      name = "InvalidArgument";
      break;
    case StatusCode::kIOError:
      name = "IOError";
      break;
    case StatusCode::kAborted:
      name = "Aborted";
      break;
  }
  if (message_.empty()) {
    return std::string(name);
  }
  return std::string(name) + ": " + message_;
}

BlobIndex BlobIndex::MakeInline(std::string value) {
  BlobIndex index;
  index.type = BlobIndexType::kInline;
  index.inline_value = std::move(value);
  return index;
}

BlobIndex BlobIndex::MakeInlineTTL(std::string value,
                                   std::uint64_t expiration) {
  BlobIndex index;
  index.type = BlobIndexType::kInlineTTL;
  index.inline_value = std::move(value);
  index.expiration = expiration;
  return index;
}

BlobIndex BlobIndex::MakeBlob(std::uint64_t file_number,
                              std::uint64_t offset, std::uint64_t size,
                              std::uint32_t crc,
                              CompressionType compression,
                              std::uint64_t expiration) {
  BlobIndex index;
  index.type = BlobIndexType::kBlob;
  index.blob_file_number = file_number;
  index.offset = offset;
  index.size = size;
  index.crc = crc;
  index.compression = compression;
  index.expiration = expiration;
  return index;
}

BlobIndex BlobIndex::MakeDeletion(std::uint64_t expiration) {
  BlobIndex index;
  index.type = BlobIndexType::kDeletion;
  index.expiration = expiration;
  return index;
}

std::string BlobIndex::Encode() const {
  std::string out;
  AppendFixed8(&out, kEncodingVersion);
  AppendFixed8(&out, static_cast<std::uint8_t>(type));
  switch (type) {
    case BlobIndexType::kInline:
      AppendFixed32(&out, static_cast<std::uint32_t>(inline_value.size()));
      out.append(inline_value);
      break;
    case BlobIndexType::kInlineTTL:
      AppendFixed64(&out, expiration);
      AppendFixed32(&out, static_cast<std::uint32_t>(inline_value.size()));
      out.append(inline_value);
      break;
    case BlobIndexType::kBlob:
      AppendBlobFields(&out, *this);
      break;
    case BlobIndexType::kDeletion:
      AppendFixed64(&out, expiration);
      break;
  }
  return out;
}

Status BlobIndex::Decode(const std::string& encoded, BlobIndex* out) {
  SliceReader reader(encoded);
  std::uint8_t version = 0;
  std::uint8_t tag = 0;
  if (!reader.ReadFixed8(&version) || !reader.ReadFixed8(&tag)) {
    return Status::Corruption("blob index too short");
  }
  if (version != kEncodingVersion) {
    return Status::Corruption("unsupported blob index encoding version");
  }

  BlobIndex index;
  switch (static_cast<BlobIndexType>(tag)) {
    case BlobIndexType::kInline:
    case BlobIndexType::kInlineTTL: {
      if (tag == static_cast<std::uint8_t>(BlobIndexType::kInlineTTL)) {
        if (!reader.ReadFixed64(&index.expiration)) {
          return Status::Corruption("truncated inline TTL blob index");
        }
        index.type = BlobIndexType::kInlineTTL;
      } else {
        index.type = BlobIndexType::kInline;
      }
      std::uint32_t length = 0;
      if (!reader.ReadFixed32(&length)) {
        return Status::Corruption("truncated inline blob index length");
      }
      if (!reader.ReadBytes(length, &index.inline_value)) {
        return Status::Corruption("truncated inline blob index value");
      }
      break;
    }
    case BlobIndexType::kBlob: {
      index.type = BlobIndexType::kBlob;
      std::uint8_t compression = 0;
      if (!reader.ReadFixed64(&index.blob_file_number) ||
          !reader.ReadFixed64(&index.offset) ||
          !reader.ReadFixed64(&index.size) ||
          !reader.ReadFixed32(&index.crc) ||
          !reader.ReadFixed8(&compression) ||
          !reader.ReadFixed64(&index.expiration)) {
        return Status::Corruption("truncated external blob index");
      }
      if (compression >
          static_cast<std::uint8_t>(CompressionType::kLz77)) {
        return Status::Corruption("unknown blob compression type");
      }
      index.compression = static_cast<CompressionType>(compression);
      break;
    }
    case BlobIndexType::kDeletion: {
      index.type = BlobIndexType::kDeletion;
      if (!reader.ReadFixed64(&index.expiration)) {
        return Status::Corruption("truncated deletion blob index");
      }
      break;
    }
    default:
      return Status::Corruption("unknown blob index type tag");
  }

  if (reader.remaining() != 0) {
    return Status::Corruption("trailing bytes in blob index");
  }
  *out = std::move(index);
  return Status::Ok();
}

}  // namespace mini_blobdb
