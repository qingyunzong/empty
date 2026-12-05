#include "blob_file.hpp"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <ios>

#include "coding.hpp"
#include "compression.hpp"
#include "crc32.hpp"

namespace mini_blobdb {

namespace fs = std::filesystem;

namespace {

// Fixed record header: magic(4) + payload_len(8) + key_len(4) +
// expiration(8) + compression(1) + crc(4) = 29 bytes.
constexpr std::size_t kRecordHeaderSize = 29;

std::string IOErrorMessage(const std::string& context) {
  return context + ": " + std::strerror(errno);
}

}  // namespace

std::string BlobFileName(std::uint64_t file_number) {
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%012llu.blob",
                static_cast<unsigned long long>(file_number));
  return std::string(buffer);
}

BlobFileWriter::~BlobFileWriter() {
  if (stream_.is_open()) {
    stream_.close();
  }
}

Status BlobFileWriter::Create(const std::string& directory,
                              std::uint64_t file_number) {
  file_number_ = file_number;
  path_ = (fs::path(directory) / BlobFileName(file_number)).string();
  stream_.open(path_, std::ios::binary | std::ios::out | std::ios::trunc);
  if (!stream_.is_open()) {
    return Status::IOError(IOErrorMessage("cannot create blob file " + path_));
  }

  std::string header;
  AppendFixed32(&header, kBlobHeaderMagic);
  AppendFixed32(&header, kBlobFormatVersion);
  AppendFixed64(&header, file_number);
  header.append(16, '\0');
  stream_.write(header.data(), static_cast<std::streamsize>(header.size()));
  if (!stream_) {
    return Status::IOError(IOErrorMessage("cannot write blob header"));
  }
  file_size_ = header.size();
  return Status::Ok();
}

Status BlobFileWriter::Append(const std::string& key,
                              const std::string& stored_payload,
                              CompressionType compression,
                              std::uint64_t expiration,
                              std::uint64_t* offset,
                              std::uint64_t* stored_size,
                              std::uint32_t* crc) {
  if (!stream_.is_open() || sealed_) {
    return Status::InvalidArgument("blob writer is not appendable");
  }
  if (key.size() > std::numeric_limits<std::uint32_t>::max()) {
    return Status::InvalidArgument("blob record key too large");
  }

  const std::uint64_t record_offset = file_size_;

  // CRC covers compression/expiration/framing metadata, key and payload, but
  // excludes the leading magic and the CRC field itself.
  std::uint32_t record_crc = 0;
  record_crc = Crc32(&expiration, sizeof(expiration), record_crc);
  const std::uint8_t compression_byte =
      static_cast<std::uint8_t>(compression);
  record_crc = Crc32(&compression_byte, 1, record_crc);
  const std::uint64_t payload_length = stored_payload.size();
  record_crc = Crc32(&payload_length, sizeof(payload_length), record_crc);
  record_crc = Crc32(key, record_crc);
  record_crc = Crc32(stored_payload, record_crc);

  std::string frame;
  AppendFixed32(&frame, kBlobRecordMagic);
  AppendFixed64(&frame,
                static_cast<std::uint64_t>(stored_payload.size()));
  AppendFixed32(&frame, static_cast<std::uint32_t>(key.size()));
  AppendFixed64(&frame, expiration);
  AppendFixed8(&frame, compression_byte);
  AppendFixed32(&frame, record_crc);
  frame.append(key);
  frame.append(stored_payload);

  stream_.write(frame.data(), static_cast<std::streamsize>(frame.size()));
  if (!stream_) {
    return Status::IOError(IOErrorMessage("cannot append blob record"));
  }
  stream_.flush();
  if (!stream_) {
    return Status::IOError(IOErrorMessage("cannot flush blob record"));
  }
  file_size_ += frame.size();
  ++record_count_;

  *offset = record_offset;
  *stored_size = stored_payload.size();
  *crc = record_crc;
  return Status::Ok();
}

Status BlobFileWriter::Sync() {
  if (!stream_.is_open()) {
    return Status::InvalidArgument("blob writer already closed");
  }
  stream_.flush();
  if (!stream_) {
    return Status::IOError(IOErrorMessage("flush failed"));
  }
  return Status::Ok();
}

Status BlobFileWriter::Seal() {
  if (!stream_.is_open()) {
    return Status::InvalidArgument("blob writer already closed");
  }
  if (sealed_) {
    return Status::Ok();
  }
  std::string marker;
  AppendFixed32(&marker, kBlobEofMagic);
  AppendFixed64(&marker, record_count_);
  stream_.write(marker.data(), static_cast<std::streamsize>(marker.size()));
  if (!stream_) {
    return Status::IOError(IOErrorMessage("cannot write EOF marker"));
  }
  file_size_ += marker.size();
  sealed_ = true;
  return Sync();
}

Status BlobFileWriter::Close() {
  if (!stream_.is_open()) {
    return Status::Ok();
  }
  stream_.close();
  if (!stream_) {
    return Status::IOError(IOErrorMessage("close failed"));
  }
  return Status::Ok();
}

BlobFileReader::~BlobFileReader() {
  Close();
}

Status BlobFileReader::Open(const std::string& path,
                            std::uint64_t expected_file_number) {
  path_ = path;
  stream_.open(path_, std::ios::binary | std::ios::in);
  if (!stream_.is_open()) {
    return Status::IOError(IOErrorMessage("cannot open blob file " + path_));
  }

  char header[kBlobHeaderSize];
  stream_.read(header, static_cast<std::streamsize>(sizeof(header)));
  if (stream_.gcount() != static_cast<std::streamsize>(sizeof(header))) {
    return Status::Corruption("blob file header truncated: " + path_);
  }
  SliceReader reader(header, sizeof(header));
  std::uint32_t magic = 0;
  std::uint32_t version = 0;
  std::uint64_t file_number = 0;
  if (!reader.ReadFixed32(&magic) || !reader.ReadFixed32(&version) ||
      !reader.ReadFixed64(&file_number)) {
    return Status::Corruption("unreadable blob header: " + path_);
  }
  if (magic != kBlobHeaderMagic) {
    return Status::Corruption("bad blob header magic: " + path_);
  }
  if (version != kBlobFormatVersion) {
    return Status::Corruption("unsupported blob format version: " + path_);
  }
  if (file_number != expected_file_number) {
    return Status::Corruption("blob file number mismatch: " + path_);
  }
  header_file_number_ = file_number;
  return Status::Ok();
}

void BlobFileReader::Close() {
  if (stream_.is_open()) {
    stream_.close();
  }
}

std::uint64_t BlobFileReader::file_size() const {
  if (!stream_.is_open()) {
    return 0;
  }
  std::error_code error;
  const auto size = fs::file_size(path_, error);
  if (error) {
    return 0;
  }
  return static_cast<std::uint64_t>(size);
}

Status BlobFileReader::ReadAt(std::uint64_t offset, BlobRecord* record) {
  if (!stream_.is_open()) {
    return Status::InvalidArgument("blob reader not open");
  }
  stream_.clear();
  stream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
  if (!stream_) {
    return Status::IOError("seek failed in blob file");
  }

  char fixed[kRecordHeaderSize];
  stream_.read(fixed, static_cast<std::streamsize>(sizeof(fixed)));
  if (stream_.gcount() != static_cast<std::streamsize>(sizeof(fixed))) {
    return Status::Corruption("truncated blob record header");
  }

  SliceReader prefix(fixed, sizeof(fixed));
  std::uint32_t magic = 0;
  std::uint64_t payload_len = 0;
  std::uint32_t key_len = 0;
  std::uint64_t expiration = 0;
  std::uint8_t compression_byte = 0;
  std::uint32_t stored_crc = 0;
  if (!prefix.ReadFixed32(&magic) ||
      !prefix.ReadFixed64(&payload_len) ||
      !prefix.ReadFixed32(&key_len) ||
      !prefix.ReadFixed64(&expiration) ||
      !prefix.ReadFixed8(&compression_byte) ||
      !prefix.ReadFixed32(&stored_crc)) {
    return Status::Corruption("unreadable blob record prefix");
  }
  if (magic != kBlobRecordMagic) {
    return Status::Corruption("bad blob record magic");
  }
  if (compression_byte >
      static_cast<std::uint8_t>(CompressionType::kLz77)) {
    return Status::Corruption("unknown blob record compression");
  }

  std::string key;
  key.resize(key_len);
  if (key_len > 0) {
    stream_.read(key.data(), static_cast<std::streamsize>(key.size()));
    if (stream_.gcount() != static_cast<std::streamsize>(key.size())) {
      return Status::Corruption("truncated blob record key");
    }
  }

  std::string stored_payload;
  stored_payload.resize(static_cast<std::size_t>(payload_len));
  if (payload_len > 0) {
    stream_.read(stored_payload.data(),
                 static_cast<std::streamsize>(stored_payload.size()));
    if (stream_.gcount() !=
        static_cast<std::streamsize>(stored_payload.size())) {
      return Status::Corruption("truncated blob record payload");
    }
  }

  std::uint32_t actual_crc = 0;
  actual_crc = Crc32(&expiration, sizeof(expiration), actual_crc);
  actual_crc = Crc32(&compression_byte, 1, actual_crc);
  actual_crc = Crc32(&payload_len, sizeof(payload_len), actual_crc);
  actual_crc = Crc32(key, actual_crc);
  actual_crc = Crc32(stored_payload, actual_crc);
  if (actual_crc != stored_crc) {
    return Status::Corruption(
        "blob record CRC mismatch (bit rot or torn write)");
  }

  const auto compression =
      static_cast<CompressionType>(compression_byte);
  std::string value;
  Status decode_status = DecodePayload(compression, stored_payload, &value);
  if (!decode_status.ok()) {
    return decode_status;
  }

  record->key = std::move(key);
  record->value = std::move(value);
  record->offset = offset;
  record->stored_size = payload_len;
  record->crc = stored_crc;
  record->compression = compression;
  record->expiration = expiration;
  return Status::Ok();
}

Status BlobFileReader::ForEachRecord(
    const BlobDB::RecordCallback& callback) {
  const std::uint64_t total = file_size();
  if (total < kBlobHeaderSize) {
    return Status::Corruption("blob file smaller than header");
  }

  std::uint64_t offset = kBlobHeaderSize;
  while (offset < total) {
    // An EOF marker occupies exactly the remaining bytes of a sealed file.
    if (offset + kBlobEofSize == total) {
      stream_.clear();
      stream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
      char marker[kBlobEofSize];
      stream_.read(marker, static_cast<std::streamsize>(sizeof(marker)));
      if (stream_.gcount() !=
          static_cast<std::streamsize>(sizeof(marker))) {
        return Status::Corruption("truncated EOF marker");
      }
      SliceReader reader(marker, sizeof(marker));
      std::uint32_t eof_magic = 0;
      std::uint64_t expected_records = 0;
      if (!reader.ReadFixed32(&eof_magic) ||
          !reader.ReadFixed64(&expected_records)) {
        return Status::Corruption("unreadable EOF marker");
      }
      if (eof_magic != kBlobEofMagic) {
        return Status::Corruption("missing EOF marker (truncated blob file)");
      }
      return Status::Ok();
    }

    BlobRecord record;
    Status status = ReadAt(offset, &record);
    if (!status.ok()) {
      return status;
    }
    const std::uint64_t frame_size =
        static_cast<std::uint64_t>(kRecordHeaderSize) +
        static_cast<std::uint64_t>(record.key.size()) +
        record.stored_size;
    const std::uint64_t next_offset = offset + frame_size;
    if (!callback(record, offset)) {
      return Status::Ok();
    }
    offset = next_offset;
  }
  return Status::Corruption("blob file missing EOF marker");
}

}  // namespace mini_blobdb
