#pragma once

#include <cstdint>
#include <fstream>
#include <string>

#include "mini_blobdb/blobdb.hpp"

namespace mini_blobdb {

// On-disk blob file layout (all integers little-endian):
//
//   Header (32 bytes)
//     magic        uint32  0x4D424C42  ("BLBM")
//     version      uint32  currently 1
//     file_number  uint64
//     reserved     16 bytes, zero
//
//   Record*
//     record_magic uint32  0x52454342  ("BCER")
//     payload_len  uint64  length of the (possibly compressed) payload
//     key_len      uint32
//     expiration   uint64  absolute expiration ms, 0 = never
//     compression  uint8
//     crc32        uint32  CRC over every following byte: compression byte is
//                          covered through header fields + key + payload
//     key          key_len bytes
//     payload      payload_len bytes
//
//   EOF marker (12 bytes)
//     eof_magic    uint32  0x464F4542  ("BEOF")
//     record_count uint64

constexpr std::uint32_t kBlobHeaderMagic = 0x4D424C42U;
constexpr std::uint32_t kBlobRecordMagic = 0x52454342U;
constexpr std::uint32_t kBlobEofMagic = 0x464F4542U;
constexpr std::uint32_t kBlobFormatVersion = 1;
constexpr std::size_t kBlobHeaderSize = 32;
constexpr std::size_t kBlobEofSize = 12;

std::string BlobFileName(std::uint64_t file_number);

// Sequential append writer for one blob file.
class BlobFileWriter {
 public:
  BlobFileWriter() = default;
  ~BlobFileWriter();

  BlobFileWriter(const BlobFileWriter&) = delete;
  BlobFileWriter& operator=(const BlobFileWriter&) = delete;

  Status Create(const std::string& directory, std::uint64_t file_number);

  // Appends one framed record. Returns the record's starting offset, stored
  // (post-compression) size and record-level CRC.
  Status Append(const std::string& key, const std::string& stored_payload,
                CompressionType compression, std::uint64_t expiration,
                std::uint64_t* offset, std::uint64_t* stored_size,
                std::uint32_t* crc);

  // Writes the EOF marker and flushes to stable storage.
  Status Seal();
  Status Sync();
  Status Close();

  std::uint64_t file_number() const { return file_number_; }
  std::uint64_t file_size() const { return file_size_; }
  std::uint64_t record_count() const { return record_count_; }
  bool is_open() const { return stream_.is_open(); }

 private:
  std::ofstream stream_;
  std::string path_;
  std::uint64_t file_number_ = 0;
  std::uint64_t file_size_ = 0;
  std::uint64_t record_count_ = 0;
  bool sealed_ = false;
};

// Random/sequential reader over a sealed or active blob file.
class BlobFileReader {
 public:
  BlobFileReader() = default;
  ~BlobFileReader();

  Status Open(const std::string& path, std::uint64_t expected_file_number);
  void Close();

  // Reads one record at an absolute offset and validates magic, framing and
  // the record-level CRC. The payload is decompressed before returning.
  Status ReadAt(std::uint64_t offset, BlobRecord* record);

  // Streams every record until the EOF marker. A missing marker or a torn
  // trailing record yields kCorruption so truncation is never silently accepted.
  Status ForEachRecord(const BlobDB::RecordCallback& callback);

  std::uint64_t file_size() const;

 private:
  std::string path_;
  std::ifstream stream_;
  std::uint64_t header_file_number_ = 0;
};

}  // namespace mini_blobdb
