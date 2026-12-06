#include "titan/blob_file.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <limits>
#include <utility>

#include "titan/coding.h"
#include "titan/crc32c.h"

namespace titan {
namespace {

Status WriteAll(int fd, const void* data, std::size_t length) {
  const auto* pointer = static_cast<const char*>(data);
  std::size_t written = 0;
  while (written < length) {
    const ssize_t result = ::write(fd, pointer + written, length - written);
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::IoError(std::string("BlobFile write failed: ") +
                             std::strerror(errno));
    }
    if (result == 0) {
      return Status::IoError("BlobFile write produced zero bytes");
    }
    written += static_cast<std::size_t>(result);
  }
  return Status::OK();
}

Status PWriteAll(int fd, uint64_t offset, const void* data,
                 std::size_t length) {
  const auto* pointer = static_cast<const char*>(data);
  std::size_t written = 0;
  while (written < length) {
    const ssize_t result = ::pwrite(
        fd, pointer + written, length - written,
        static_cast<off_t>(offset + static_cast<uint64_t>(written)));
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::IoError(std::string("BlobFile pwrite failed: ") +
                             std::strerror(errno));
    }
    if (result == 0) {
      return Status::IoError("BlobFile pwrite produced zero bytes");
    }
    written += static_cast<std::size_t>(result);
  }
  return Status::OK();
}

Status PReadAll(int fd, uint64_t offset, void* data, std::size_t length) {
  auto* pointer = static_cast<char*>(data);
  std::size_t read_total = 0;
  while (read_total < length) {
    const ssize_t result = ::pread(
        fd, pointer + read_total, length - read_total,
        static_cast<off_t>(offset + static_cast<uint64_t>(read_total)));
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Status::IoError(std::string("BlobFile pread failed: ") +
                             std::strerror(errno));
    }
    if (result == 0) {
      return Status::Corruption("BlobFile read reached unexpected EOF");
    }
    read_total += static_cast<std::size_t>(result);
  }
  return Status::OK();
}

Status FileSize(int fd, uint64_t* size) {
  struct stat stat_buffer {};
  if (::fstat(fd, &stat_buffer) != 0) {
    return Status::IoError(std::string("BlobFile fstat failed: ") +
                           std::strerror(errno));
  }
  if (stat_buffer.st_size < 0) {
    return Status::IoError("BlobFile has negative size");
  }
  *size = static_cast<uint64_t>(stat_buffer.st_size);
  return Status::OK();
}

uint32_t CrcOverPrefixAndPayload(const char* prefix,
                                 std::size_t prefix_length,
                                 const std::string& payload) {
  Crc32C::Hasher hasher;
  hasher.Update(prefix, prefix_length);
  hasher.Update(payload.data(), payload.size());
  return hasher.Final();
}

Status CheckMagic(const char* buffer, const char expected[4],
                  const char* what) {
  if (std::memcmp(buffer, expected, 4) != 0) {
    return Status::Corruption(std::string("Bad BlobFile ") + what + " magic");
  }
  return Status::OK();
}

Status ValidateFileHeader(int fd, uint64_t* file_number) {
  char header[kFileHeaderSize];
  Status status = PReadAll(fd, 0, header, sizeof(header));
  if (!status.ok()) {
    return status;
  }
  status = CheckMagic(header, kFileMagic, "file header");
  if (!status.ok()) {
    return status;
  }
  if (coding::GetFixed16LE(header + 4) != kBlobFileFormatVersion) {
    return Status::Corruption("Unsupported BlobFile format version");
  }
  if (coding::GetFixed16LE(header + 6) != kFileHeaderSize) {
    return Status::Corruption("BlobFile header size mismatch");
  }
  const uint32_t header_crc =
      coding::GetFixed32LE(header + kFileHeaderSize - 4);
  if (Crc32C::Compute(header, kFileHeaderSize - 4) != header_crc) {
    return Status::Corruption("BlobFile header CRC32C mismatch");
  }
  *file_number = coding::GetFixed64LE(header + 8);
  return Status::OK();
}

}  // namespace

BlobFileWriter::~BlobFileWriter() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Status BlobFileWriter::Create(const std::string& path, uint64_t file_number,
                              const BlobFileOptions& options,
                              std::unique_ptr<BlobFileWriter>* writer) {
  if (writer == nullptr) {
    return Status::InvalidArgument("BlobFileWriter::Create: null writer out");
  }
  if (options.block_payload_target == 0) {
    return Status::InvalidArgument(
        "BlobFileOptions.block_payload_target must be positive");
  }
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    return Status::IoError(std::string("Cannot create BlobFile ") + path +
                           ": " + std::strerror(errno));
  }

  std::unique_ptr<BlobFileWriter> instance(new BlobFileWriter());
  instance->fd_ = fd;
  instance->path_ = path;
  instance->file_number_ = file_number;
  instance->options_ = options;

  Status status = instance->WriteHeader();
  if (!status.ok()) {
    return status;
  }
  *writer = std::move(instance);
  return Status::OK();
}

Status BlobFileWriter::WriteHeader() {
  char header[kFileHeaderSize] = {};
  std::memcpy(header, kFileMagic, 4);
  coding::PutFixed16LE(header + 4, kBlobFileFormatVersion);
  coding::PutFixed16LE(header + 6, static_cast<uint16_t>(kFileHeaderSize));
  coding::PutFixed64LE(header + 8, file_number_);
  coding::PutFixed32LE(
      header + 16, static_cast<uint32_t>(options_.block_payload_target));
  coding::PutFixed32LE(header + 20, 0);  // flags
  const uint32_t crc = Crc32C::Compute(header, kFileHeaderSize - 4);
  coding::PutFixed32LE(header + 24, crc);
  Status status = WriteAll(fd_, header, sizeof(header));
  if (!status.ok()) {
    return status;
  }
  file_offset_ = kFileHeaderSize;
  return Status::OK();
}

Status BlobFileWriter::Add(std::string_view key, std::string_view value,
                           BlobIndex* index) {
  if (finished_) {
    return Status::InvalidArgument("BlobFileWriter::Add on finished file");
  }
  if (fd_ < 0) {
    return Status::IoError("BlobFileWriter::Add on closed file");
  }
  if (key.size() > std::numeric_limits<uint32_t>::max() ||
      value.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("Blob record key/value too large");
  }
  const auto key_length = static_cast<uint32_t>(key.size());
  const auto value_length = static_cast<uint32_t>(value.size());
  const uint64_t record_size =
      kRecordLengthPrefixSize + static_cast<uint64_t>(key_length) +
      static_cast<uint64_t>(value_length) + kRecordCrcSize;

  if (block_record_count_ > 0 &&
      block_payload_size_ + record_size >
          static_cast<uint64_t>(options_.block_payload_target)) {
    Status status = FlushBlock();
    if (!status.ok()) {
      return status;
    }
  }

  if (block_record_count_ == 0) {
    // Reserve the 16-byte block header; its final fields and CRC are patched
    // in by FlushBlock once the payload size is known.
    block_offset_ = file_offset_;
    char placeholder[kBlockHeaderSize] = {};
    Status status = WriteAll(fd_, placeholder, sizeof(placeholder));
    if (!status.ok()) {
      return status;
    }
    file_offset_ += kBlockHeaderSize;
    block_payload_size_ = 0;
    block_record_count_ = 0;
  }

  const uint64_t record_offset = file_offset_;

  std::string record;
  record.reserve(static_cast<std::size_t>(record_size));
  char prefix[kRecordLengthPrefixSize];
  coding::PutFixed32LE(prefix, key_length);
  coding::PutFixed32LE(prefix + 4, value_length);
  record.append(prefix, sizeof(prefix));
  record.append(key.data(), key.size());
  record.append(value.data(), value.size());
  const uint32_t record_crc =
      Crc32C::Compute(record.data(), record.size());
  char crc_bytes[kRecordCrcSize];
  coding::PutFixed32LE(crc_bytes, record_crc);
  record.append(crc_bytes, sizeof(crc_bytes));

  // Persist the record immediately so its BlobIndex is resolvable as soon as
  // the upper layer publishes the pointer.
  Status status = WriteAll(fd_, record.data(), record.size());
  if (!status.ok()) {
    return status;
  }
  file_offset_ += record_size;
  block_payload_size_ += record_size;
  ++block_record_count_;

  if (index != nullptr) {
    *index = BlobIndex{file_number_, record_offset, record_size};
  }
  return Status::OK();
}

Status BlobFileWriter::FlushBlock() {
  if (block_record_count_ == 0) {
    return Status::OK();
  }
  if (block_payload_size_ > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("Blob block payload too large");
  }
  const auto payload_size = static_cast<uint32_t>(block_payload_size_);
  const uint32_t record_count = block_record_count_;

  // The payload is already on disk; read it back to bind the block CRC to the
  // exact bytes that were written.
  std::string payload(static_cast<std::size_t>(block_payload_size_), '\0');
  Status status = PReadAll(fd_, block_offset_ + kBlockHeaderSize,
                           payload.data(), payload.size());
  if (!status.ok()) {
    return status;
  }

  char header[kBlockHeaderSize] = {};
  std::memcpy(header, kBlockMagic, 4);
  coding::PutFixed32LE(header + 4, payload_size);
  coding::PutFixed32LE(header + 8, record_count);
  const uint32_t block_crc =
      CrcOverPrefixAndPayload(header, kBlockHeaderSize - 4, payload);
  coding::PutFixed32LE(header + 12, block_crc);

  status = PWriteAll(fd_, block_offset_, header, sizeof(header));
  if (!status.ok()) {
    return status;
  }

  const uint32_t block_size = static_cast<uint32_t>(
      kBlockHeaderSize + static_cast<std::size_t>(payload_size));
  index_entries_.push_back(BlockIndexEntry{
      block_offset_, block_size, payload_size, record_count, block_crc});

  block_record_count_ = 0;
  block_payload_size_ = 0;
  block_offset_ = 0;
  return Status::OK();
}

Status BlobFileWriter::Finish() {
  if (finished_) {
    return Status::OK();
  }
  if (fd_ < 0) {
    return Status::IoError("BlobFileWriter::Finish on closed file");
  }
  Status status = FlushBlock();
  if (!status.ok()) {
    return status;
  }

  std::string index_section;
  index_section.reserve(index_entries_.size() * kBlockIndexEntrySize +
                        kIndexTrailerSize);
  for (const BlockIndexEntry& entry : index_entries_) {
    char entry_bytes[kBlockIndexEntrySize];
    coding::PutFixed64LE(entry_bytes + 0, entry.offset);
    coding::PutFixed32LE(entry_bytes + 8, entry.block_size);
    coding::PutFixed32LE(entry_bytes + 12, entry.payload_size);
    coding::PutFixed32LE(entry_bytes + 16, entry.record_count);
    coding::PutFixed32LE(entry_bytes + 20, entry.crc32c);
    index_section.append(entry_bytes, sizeof(entry_bytes));
  }
  const uint64_t index_offset = file_offset_;
  if (index_entries_.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("too many block index entries");
  }
  const auto index_count = static_cast<uint32_t>(index_entries_.size());
  char count_bytes[4];
  coding::PutFixed32LE(count_bytes, index_count);
  index_section.append(count_bytes, sizeof(count_bytes));
  const uint32_t index_crc =
      Crc32C::Compute(index_section.data(), index_section.size());
  char index_crc_bytes[4];
  coding::PutFixed32LE(index_crc_bytes, index_crc);
  index_section.append(index_crc_bytes, sizeof(index_crc_bytes));
  const uint64_t index_length =
      static_cast<uint64_t>(index_section.size());

  status = WriteAll(fd_, index_section.data(), index_section.size());
  if (!status.ok()) {
    return status;
  }
  file_offset_ += index_length;

  char footer[kFooterSize] = {};
  std::memcpy(footer, kFooterMagic, 4);
  coding::PutFixed64LE(footer + 4, index_offset);
  coding::PutFixed64LE(footer + 12, index_length);
  coding::PutFixed64LE(footer + 20, file_number_);
  const uint32_t footer_crc =
      Crc32C::Compute(footer, kFooterSize - 4);
  coding::PutFixed32LE(footer + 28, footer_crc);
  status = WriteAll(fd_, footer, sizeof(footer));
  if (!status.ok()) {
    return status;
  }
  file_offset_ += kFooterSize;

  if (options_.sync_on_finish && ::fsync(fd_) != 0) {
    return Status::IoError(std::string("BlobFile fsync failed: ") +
                           std::strerror(errno));
  }
  if (::close(fd_) != 0) {
    fd_ = -1;
    return Status::IoError(std::string("BlobFile close failed: ") +
                           std::strerror(errno));
  }
  fd_ = -1;
  finished_ = true;
  return Status::OK();
}

BlobFileReader::~BlobFileReader() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Status BlobFileReader::Open(const std::string& path,
                            std::unique_ptr<BlobFileReader>* reader) {
  if (reader == nullptr) {
    return Status::InvalidArgument("BlobFileReader::Open: null reader out");
  }
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return Status::NotFound(std::string("Cannot open BlobFile ") + path +
                            ": " + std::strerror(errno));
  }
  std::unique_ptr<BlobFileReader> instance(new BlobFileReader());
  instance->fd_ = fd;
  instance->path_ = path;

  Status status = FileSize(fd, &instance->file_size_);
  if (!status.ok()) {
    return status;
  }
  if (instance->file_size_ < kFileHeaderSize + kFooterSize) {
    return Status::Corruption("BlobFile too small to contain header/footer");
  }
  status = ValidateFileHeader(fd, &instance->file_number_);
  if (!status.ok()) {
    return status;
  }
  status = instance->ReadFooterAndIndex();
  if (!status.ok()) {
    return status;
  }
  instance->complete_ = true;
  *reader = std::move(instance);
  return Status::OK();
}

Status BlobFileReader::OpenRandomAccess(
    const std::string& path, std::unique_ptr<BlobFileReader>* reader) {
  if (reader == nullptr) {
    return Status::InvalidArgument(
        "BlobFileReader::OpenRandomAccess: null reader out");
  }
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    return Status::NotFound(std::string("Cannot open BlobFile ") + path +
                            ": " + std::strerror(errno));
  }
  std::unique_ptr<BlobFileReader> instance(new BlobFileReader());
  instance->fd_ = fd;
  instance->path_ = path;
  Status status = FileSize(fd, &instance->file_size_);
  if (!status.ok()) {
    return status;
  }
  if (instance->file_size_ < kFileHeaderSize) {
    return Status::Corruption("BlobFile smaller than its header");
  }
  status = ValidateFileHeader(fd, &instance->file_number_);
  if (!status.ok()) {
    return status;
  }
  instance->complete_ = false;
  *reader = std::move(instance);
  return Status::OK();
}

Status BlobFileReader::ReadFooterAndIndex() {
  const uint64_t footer_offset = file_size_ - kFooterSize;
  char footer[kFooterSize];
  Status status = PReadAll(fd_, footer_offset, footer, sizeof(footer));
  if (!status.ok()) {
    return status;
  }
  status = CheckMagic(footer, kFooterMagic, "footer");
  if (!status.ok()) {
    return status;
  }
  const uint32_t footer_crc =
      coding::GetFixed32LE(footer + kFooterSize - 4);
  if (Crc32C::Compute(footer, kFooterSize - 4) != footer_crc) {
    return Status::Corruption("BlobFile footer CRC32C mismatch");
  }
  const uint64_t index_offset = coding::GetFixed64LE(footer + 4);
  const uint64_t index_length = coding::GetFixed64LE(footer + 12);
  const uint64_t footer_file_number = coding::GetFixed64LE(footer + 20);
  if (footer_file_number != file_number_) {
    return Status::Corruption("BlobFile footer file_number mismatch");
  }
  if (index_length < kIndexTrailerSize ||
      index_offset + index_length > file_size_ - kFooterSize) {
    return Status::Corruption("BlobFile block index range invalid");
  }

  std::string index_bytes(static_cast<std::size_t>(index_length), '\0');
  status = PReadAll(fd_, index_offset, index_bytes.data(),
                    index_bytes.size());
  if (!status.ok()) {
    return status;
  }
  const auto index_crc_stored = coding::GetFixed32LE(
      index_bytes.data() + index_bytes.size() - kRecordCrcSize);
  const uint32_t index_crc_actual = Crc32C::Compute(
      index_bytes.data(), index_bytes.size() - kRecordCrcSize);
  if (index_crc_stored != index_crc_actual) {
    return Status::Corruption("BlobFile block index CRC32C mismatch");
  }
  const uint32_t entry_count = coding::GetFixed32LE(
      index_bytes.data() + index_bytes.size() - kIndexTrailerSize);
  const uint64_t expected_entries_bytes =
      static_cast<uint64_t>(entry_count) * kBlockIndexEntrySize;
  if (expected_entries_bytes + kIndexTrailerSize != index_length) {
    return Status::Corruption("BlobFile block index count/length mismatch");
  }

  block_index_.reserve(static_cast<std::size_t>(entry_count));
  for (uint32_t i = 0; i < entry_count; ++i) {
    const char* entry =
        index_bytes.data() + static_cast<std::size_t>(i) *
                                 kBlockIndexEntrySize;
    BlockIndexEntry parsed;
    parsed.offset = coding::GetFixed64LE(entry + 0);
    parsed.block_size = coding::GetFixed32LE(entry + 8);
    parsed.payload_size = coding::GetFixed32LE(entry + 12);
    parsed.record_count = coding::GetFixed32LE(entry + 16);
    parsed.crc32c = coding::GetFixed32LE(entry + 20);
    if (static_cast<uint64_t>(parsed.offset) + parsed.block_size >
        file_size_ - kFooterSize) {
      return Status::Corruption("BlobFile block entry out of range");
    }
    if (static_cast<uint64_t>(kBlockHeaderSize) + parsed.payload_size !=
        parsed.block_size) {
      return Status::Corruption("BlobFile block size fields inconsistent");
    }
    block_index_.push_back(parsed);
  }
  return Status::OK();
}

Status BlobFileReader::ReadRecord(const BlobIndex& index,
                                  BlobRecord* record) const {
  if (record == nullptr) {
    return Status::InvalidArgument("ReadRecord: null record out");
  }
  if (index.file_number != file_number_) {
    return Status::InvalidArgument(
        "ReadRecord: BlobIndex file_number does not match reader");
  }
  if (index.size < kRecordLengthPrefixSize + kRecordCrcSize) {
    return Status::Corruption("ReadRecord: index size below record minimum");
  }
  // The reader may be a cached random-access handle on the still-active append
  // file, which grows after open; use the current size for the range check.
  uint64_t current_file_size = 0;
  Status size_status = FileSize(fd_, &current_file_size);
  if (!size_status.ok()) {
    return size_status;
  }
  if (index.offset > current_file_size ||
      index.size > current_file_size - index.offset) {
    return Status::Corruption("ReadRecord: index range out of file");
  }

  std::string buffer(static_cast<std::size_t>(index.size), '\0');
  Status status = PReadAll(fd_, index.offset, buffer.data(), buffer.size());
  if (!status.ok()) {
    return status;
  }
  const auto key_length = coding::GetFixed32LE(buffer.data() + 0);
  const auto value_length = coding::GetFixed32LE(buffer.data() + 4);
  const uint64_t expected_size =
      kRecordLengthPrefixSize + static_cast<uint64_t>(key_length) +
      static_cast<uint64_t>(value_length) + kRecordCrcSize;
  if (expected_size != index.size) {
    return Status::Corruption("ReadRecord: record length framing mismatch");
  }
  const uint32_t stored_crc = coding::GetFixed32LE(
      buffer.data() + buffer.size() - kRecordCrcSize);
  const uint32_t actual_crc =
      Crc32C::Compute(buffer.data(), buffer.size() - kRecordCrcSize);
  if (stored_crc != actual_crc) {
    return Status::Corruption("ReadRecord: record CRC32C mismatch");
  }

  record->index = index;
  record->key.assign(buffer.data() + kRecordLengthPrefixSize,
                     static_cast<std::size_t>(key_length));
  record->value.assign(
      buffer.data() + kRecordLengthPrefixSize + key_length,
      static_cast<std::size_t>(value_length));
  return Status::OK();
}

Status BlobFileReader::Scan(
    const std::function<bool(const BlobRecord&)>& callback) const {
  for (const BlockIndexEntry& entry : block_index_) {
    std::string block(static_cast<std::size_t>(entry.block_size), '\0');
    Status status =
        PReadAll(fd_, entry.offset, block.data(), block.size());
    if (!status.ok()) {
      return status;
    }
    status = CheckMagic(block.data(), kBlockMagic, "block");
    if (!status.ok()) {
      return status;
    }
    const uint32_t payload_size =
        coding::GetFixed32LE(block.data() + 4);
    const uint32_t record_count =
        coding::GetFixed32LE(block.data() + 8);
    const uint32_t stored_crc = coding::GetFixed32LE(block.data() + 12);
    if (payload_size != entry.payload_size ||
        record_count != entry.record_count || stored_crc != entry.crc32c) {
      return Status::Corruption("Scan: block index entry mismatch");
    }
    if (static_cast<uint64_t>(kBlockHeaderSize) + payload_size !=
        entry.block_size) {
      return Status::Corruption("Scan: block size inconsistent");
    }
    const uint32_t actual_crc = CrcOverPrefixAndPayload(
        block.data(), kBlockHeaderSize - 4,
        block.substr(kBlockHeaderSize));
    if (actual_crc != stored_crc) {
      return Status::Corruption("Scan: block CRC32C mismatch");
    }

    std::size_t cursor = kBlockHeaderSize;
    const std::size_t block_end = block.size();
    uint32_t seen_records = 0;
    while (cursor < block_end) {
      if (block_end - cursor < kRecordLengthPrefixSize + kRecordCrcSize) {
        return Status::Corruption("Scan: truncated record prefix");
      }
      const char* record_start = block.data() + cursor;
      const auto key_length = coding::GetFixed32LE(record_start);
      const auto value_length = coding::GetFixed32LE(record_start + 4);
      const uint64_t record_size =
          kRecordLengthPrefixSize + static_cast<uint64_t>(key_length) +
          static_cast<uint64_t>(value_length) + kRecordCrcSize;
      if (record_size > static_cast<uint64_t>(block_end - cursor)) {
        return Status::Corruption("Scan: record overruns block payload");
      }
      const auto record_size_u = static_cast<std::size_t>(record_size);
      const uint32_t record_crc_stored = coding::GetFixed32LE(
          record_start + record_size_u - kRecordCrcSize);
      const uint32_t record_crc_actual = Crc32C::Compute(
          record_start, record_size_u - kRecordCrcSize);
      if (record_crc_stored != record_crc_actual) {
        return Status::Corruption("Scan: record CRC32C mismatch");
      }

      BlobRecord record;
      record.index.file_number = file_number_;
      record.index.offset =
          entry.offset + static_cast<uint64_t>(cursor);
      record.index.size = record_size;
      record.key.assign(record_start + kRecordLengthPrefixSize,
                        static_cast<std::size_t>(key_length));
      record.value.assign(
          record_start + kRecordLengthPrefixSize + key_length,
          static_cast<std::size_t>(value_length));
      ++seen_records;
      if (!callback(record)) {
        return Status::OK();
      }
      cursor += record_size_u;
    }
    if (seen_records != entry.record_count) {
      return Status::Corruption("Scan: block record count mismatch");
    }
    if (cursor != block_end) {
      return Status::Corruption("Scan: block payload not fully consumed");
    }
  }
  return Status::OK();
}

}  // namespace titan
