#include <fstream>

#include "test_util.hpp"

namespace mini_blobdb {

namespace {

void TruncateFile(const std::string& path, std::streamoff drop_bytes) {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error) {
    throw std::runtime_error("cannot stat file: " + path);
  }
  std::ofstream stream(path,
                       std::ios::binary | std::ios::in | std::ios::out);
  if (!stream.is_open()) {
    throw std::runtime_error("cannot open file for truncation: " + path);
  }
  const auto new_size =
      static_cast<std::streamoff>(size) - drop_bytes;
  if (new_size <= 0) {
    throw std::runtime_error("refusing to truncate to non-positive size");
  }
  stream.close();
  std::filesystem::resize_file(
      path, static_cast<std::uintmax_t>(new_size), error);
  if (error) {
    throw std::runtime_error("resize failed: " + error.message());
  }
}

void FlipByte(const std::string& path, std::streamoff offset) {
  std::fstream stream(path,
                      std::ios::binary | std::ios::in | std::ios::out);
  if (!stream.is_open()) {
    throw std::runtime_error("cannot open file for bit flip: " + path);
  }
  stream.seekp(offset, std::ios::beg);
  char byte = 0;
  stream.read(&byte, 1);
  byte = static_cast<char>(byte ^ 0xFF);
  stream.seekp(offset, std::ios::beg);
  stream.write(&byte, 1);
  if (!stream) {
    throw std::runtime_error("bit flip write failed");
  }
}

}  // namespace

TEST_CASE(TruncatedBlobFileIsRejectedOnRead) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  const std::string value(4096, 'q');
  EXPECT_OK(engine.Put("key", value));
  EXPECT_OK(engine.blob_db().SealActiveFileForTest());

  KVReadResult index;
  EXPECT_OK(engine.GetIndex("key", &index));
  const std::string blob_path =
      engine.blob_db().BlobFilePath(index.index.blob_file_number);

  TruncateFile(blob_path, 64);

  std::string read_back;
  EXPECT_STATUS(StatusCode::kCorruption,
                engine.Get("key", &read_back));
}

TEST_CASE(TruncatedBlobFileIsRejectedOnScan) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("a", std::string(2048, 'a')));
  EXPECT_OK(engine.Put("b", std::string(2048, 'b')));
  KVReadResult index;
  EXPECT_OK(engine.GetIndex("a", &index));
  const std::uint64_t file_number = index.index.blob_file_number;
  EXPECT_OK(engine.Close());

  const std::string path = engine.blob_db().BlobFilePath(file_number);
  TruncateFile(path, 256);

  KVEngine reopened;
  EXPECT_OK(reopened.Open(dir.str(), options));
  int seen = 0;
  const Status scan = reopened.blob_db().ScanBlobFile(
      file_number,
      [&](const BlobRecord&, std::uint64_t) {
        ++seen;
        return true;
      });
  EXPECT_STATUS(StatusCode::kCorruption, scan);
  EXPECT_TRUE(seen >= 1);  // Records before the tear were still parsed.
}

TEST_CASE(BitFlippedPayloadFailsRecordCrc) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  const std::string value(4096, 'w');
  EXPECT_OK(engine.Put("key", value));
  KVReadResult index;
  EXPECT_OK(engine.GetIndex("key", &index));
  const std::string path =
      engine.blob_db().BlobFilePath(index.index.blob_file_number);

  // Corrupt a payload byte well past the record header.
  const std::streamoff payload_offset =
      static_cast<std::streamoff>(index.index.offset) + 40;
  FlipByte(path, payload_offset);

  std::string read_back;
  EXPECT_STATUS(StatusCode::kCorruption,
                engine.Get("key", &read_back));
}

TEST_CASE(MissingBlobFileSurfacesNotFound) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("key", std::string(1024, 'f')));
  KVReadResult index;
  EXPECT_OK(engine.GetIndex("key", &index));
  const std::string path =
      engine.blob_db().BlobFilePath(index.index.blob_file_number);

  std::error_code error;
  std::filesystem::remove(path, error);
  EXPECT_FALSE(error);

  std::string value;
  EXPECT_STATUS(StatusCode::kNotFound, engine.Get("key", &value));
}

TEST_CASE(CorruptBlobIndexEncodingRejected) {
  BlobIndex decoded;
  std::string bad_version;
  bad_version.push_back(static_cast<char>(99));
  bad_version.push_back(static_cast<char>(1));
  EXPECT_STATUS(StatusCode::kCorruption,
                BlobIndex::Decode(bad_version, &decoded));

  std::string bad_tag;
  bad_tag.push_back(static_cast<char>(1));
  bad_tag.push_back(static_cast<char>(99));
  EXPECT_STATUS(StatusCode::kCorruption,
                BlobIndex::Decode(bad_tag, &decoded));

  std::string truncated;
  truncated.push_back(static_cast<char>(1));
  truncated.push_back(
      static_cast<char>(BlobIndexType::kBlob));
  EXPECT_STATUS(StatusCode::kCorruption,
                BlobIndex::Decode(truncated, &decoded));
}

TEST_CASE(CorruptHeaderMagicRejected) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("key", std::string(1024, 'h')));
  KVReadResult index;
  EXPECT_OK(engine.GetIndex("key", &index));
  const std::string path =
      engine.blob_db().BlobFilePath(index.index.blob_file_number);
  FlipByte(path, 0);  // destroy the header magic.

  std::string value;
  EXPECT_STATUS(StatusCode::kCorruption, engine.Get("key", &value));
}

}  // namespace mini_blobdb
