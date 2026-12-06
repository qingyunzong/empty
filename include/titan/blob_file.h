#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "titan/blob_index.h"
#include "titan/status.h"

namespace titan {

// On-disk layout (all multi-byte integers are little-endian):
//
//   FileHeader (28 bytes)
//     magic "TITN" | version u16 | header_size u16 | file_number u64
//     | block_payload_target u32 | flags u32 | header_crc32c u32
//
//   Block* (one or more)
//     BlockHeader (16 bytes)
//       magic "TBLK" | payload_size u32 | record_count u32 | block_crc32c u32
//     payload: concatenated records
//       Record: key_len u32 | value_len u32 | key bytes | value bytes
//               | record_crc32c u32
//     (the block CRC covers the 12 header bytes preceding the CRC field plus
//      the whole payload; each record additionally carries its own CRC)
//
//   BlockIndex
//     BlockIndexEntry[count] (24 bytes each):
//       block_offset u64 | block_size u32 | payload_size u32
//       | record_count u32 | block_crc32c u32
//     index_count u32 | index_crc32c u32 (covers entries + count)
//
//   Footer (32 bytes, last file bytes)
//     magic "TITF" | index_offset u64 | index_length u64 | file_number u64
//     | footer_crc32c u32 (covers the preceding 28 bytes)

inline constexpr char kFileMagic[4] = {'T', 'I', 'T', 'N'};
inline constexpr char kBlockMagic[4] = {'T', 'B', 'L', 'K'};
inline constexpr char kFooterMagic[4] = {'T', 'I', 'T', 'F'};

inline constexpr uint16_t kBlobFileFormatVersion = 1;
inline constexpr std::size_t kFileHeaderSize = 28;
inline constexpr std::size_t kBlockHeaderSize = 16;
inline constexpr std::size_t kBlockIndexEntrySize = 24;
inline constexpr std::size_t kIndexTrailerSize = 8;  // count + crc
inline constexpr std::size_t kFooterSize = 32;
inline constexpr std::size_t kRecordLengthPrefixSize = 8;
inline constexpr std::size_t kRecordCrcSize = 4;

struct BlobFileOptions {
  // Flush a block once its buffered payload reaches this many bytes.
  std::size_t block_payload_target = 4096;
  // fsync the file when Finish() is called.
  bool sync_on_finish = true;
};

struct BlockIndexEntry {
  uint64_t offset = 0;       // Absolute offset of the block header.
  uint32_t block_size = 0;  // kBlockHeaderSize + payload_size.
  uint32_t payload_size = 0;
  uint32_t record_count = 0;
  uint32_t crc32c = 0;
};

struct BlobRecord {
  std::string key;
  std::string value;
  BlobIndex index;  // file_number / offset / size of this record.
};

// Sequential, append-only builder for an immutable BlobFile. A single writer
// thread is expected per instance; the resulting file is immutable after
// Finish().
class BlobFileWriter {
 public:
  static Status Create(const std::string& path, uint64_t file_number,
                       const BlobFileOptions& options,
                       std::unique_ptr<BlobFileWriter>* writer);

  BlobFileWriter(const BlobFileWriter&) = delete;
  BlobFileWriter& operator=(const BlobFileWriter&) = delete;
  ~BlobFileWriter();

  // Append one key/value record. On success *index describes the record's
  // future on-disk location (valid once the block is flushed / file finished;
  // the offset is deterministic at Add time).
  Status Add(std::string_view key, std::string_view value, BlobIndex* index);

  // Flush the buffered block, write the block index and footer, fsync and
  // close the file. Idempotent.
  Status Finish();

  uint64_t file_number() const { return file_number_; }
  uint64_t bytes_written() const { return file_offset_; }
  bool finished() const { return finished_; }

 private:
  BlobFileWriter() = default;
  Status FlushBlock();
  Status WriteHeader();

  int fd_ = -1;
  std::string path_;
  uint64_t file_number_ = 0;
  BlobFileOptions options_;
  uint64_t file_offset_ = 0;
  uint64_t block_offset_ = 0;
  uint64_t block_payload_size_ = 0;
  uint32_t block_record_count_ = 0;
  std::vector<BlockIndexEntry> index_entries_;
  bool finished_ = false;
};

// Random-position reader for a finished BlobFile. All read methods use
// positional pread() calls on a single fd, so one reader may be shared by
// multiple threads concurrently.
class BlobFileReader {
 public:
  static Status Open(const std::string& path,
                     std::unique_ptr<BlobFileReader>* reader);

  // Opens only the validated file header, without requiring the footer/block
  // index. Used for point reads against the still-active append file.
  static Status OpenRandomAccess(const std::string& path,
                                 std::unique_ptr<BlobFileReader>* reader);

  BlobFileReader(const BlobFileReader&) = delete;
  BlobFileReader& operator=(const BlobFileReader&) = delete;
  ~BlobFileReader();

  uint64_t file_number() const { return file_number_; }
  uint64_t file_size() const { return file_size_; }
  const std::vector<BlockIndexEntry>& block_index() const {
    return block_index_;
  }
  // False for a still-open active file whose footer/block index has not been
  // written yet; point ReadRecord() still works for already-appended records.
  bool complete() const { return complete_; }

  // Random-locate a single record via its BlobIndex and fully validate its
  // length framing and record CRC32C.
  Status ReadRecord(const BlobIndex& index, BlobRecord* record) const;

  // Sequentially scan every block and every record, verifying block and record
  // CRCs. Iteration stops early when the callback returns false.
  Status Scan(const std::function<bool(const BlobRecord&)>& callback) const;

 private:
  BlobFileReader() = default;
  Status ReadFooterAndIndex();

  int fd_ = -1;
  std::string path_;
  uint64_t file_number_ = 0;
  uint64_t file_size_ = 0;
  std::vector<BlockIndexEntry> block_index_;
  bool complete_ = false;
};

}  // namespace titan
