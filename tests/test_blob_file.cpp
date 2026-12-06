#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "titan/blob_file.h"
#include "test_framework.h"
#include "test_util.h"

using namespace titan;

namespace {

std::string PaddedValue(char seed, std::size_t size) {
  std::string value(size, seed);
  for (std::size_t i = 0; i < size; ++i) {
    const std::size_t seed_value =
        static_cast<std::size_t>(static_cast<unsigned char>(seed));
    value[i] = static_cast<char>((seed_value + i * 13U) & 0x7FU);
  }
  return value;
}

}  // namespace

TEST(BlobFileWriteScanAndRandomRead) {
  const std::string dir = titan_test::MakeTempDir("titan-blob-file");
  ASSERT_TRUE(!dir.empty());
  const std::string path = dir + "/blob-1.titan";

  constexpr uint64_t kFileNumber = 1;
  BlobFileOptions options;
  options.block_payload_target = 256;  // force many small blocks
  options.sync_on_finish = false;

  std::unique_ptr<BlobFileWriter> writer;
  ASSERT_STATUS_OK(BlobFileWriter::Create(path, kFileNumber, options, &writer));

  std::map<std::string, std::string> expected;
  std::vector<BlobIndex> indexes;
  for (int i = 0; i < 200; ++i) {
    const std::string key = "key-" + std::to_string(i);
    const std::size_t value_size = 1 + static_cast<std::size_t>(i % 500);
    const std::string value = PaddedValue(static_cast<char>('A' + (i % 26)),
                                          value_size);
    BlobIndex index;
    ASSERT_STATUS_OK(writer->Add(key, value, &index));
    ASSERT_EQ(index.file_number, kFileNumber);
    expected[key] = value;
    indexes.push_back(index);
  }
  // One record larger than the block target (oversized record path).
  const std::string big_key = "big-key";
  const std::string big_value = PaddedValue('Z', 20000);
  BlobIndex big_index;
  ASSERT_STATUS_OK(writer->Add(big_key, big_value, &big_index));
  expected[big_key] = big_value;
  indexes.push_back(big_index);

  ASSERT_STATUS_OK(writer->Finish());
  ASSERT_TRUE(writer->finished());
  const uint64_t file_size = writer->bytes_written();
  ASSERT_TRUE(file_size > 20000U);

  std::unique_ptr<BlobFileReader> reader;
  ASSERT_STATUS_OK(BlobFileReader::Open(path, &reader));
  ASSERT_EQ(reader->file_number(), kFileNumber);
  ASSERT_EQ(reader->file_size(), file_size);
  ASSERT_TRUE(reader->block_index().size() >= 5U);

  std::map<std::string, std::string> scanned;
  std::size_t scan_count = 0;
  ASSERT_STATUS_OK(reader->Scan([&](const BlobRecord& record) {
    ASSERT_EQ(record.index.file_number, kFileNumber);
    ASSERT_TRUE(record.index.size >= 12U);
    scanned[record.key] = record.value;
    ++scan_count;
    return true;
  }));
  ASSERT_EQ(scan_count, expected.size());
  ASSERT_EQ(scanned, expected);

  // Random positioning through every BlobIndex produced at write time.
  for (const BlobIndex& index : indexes) {
    BlobRecord record;
    ASSERT_STATUS_OK(reader->ReadRecord(index, &record));
    ASSERT_EQ(record.index, index);
    ASSERT_EQ(record.value, expected[record.key]);
  }

  // Reopening yields identical block index.
  std::unique_ptr<BlobFileReader> reader2;
  ASSERT_STATUS_OK(BlobFileReader::Open(path, &reader2));
  ASSERT_EQ(reader2->block_index().size(), reader->block_index().size());

  titan_test::RemoveAll(dir);
}

TEST(BlobFileDetectsRecordAndBlockCorruption) {
  const std::string dir = titan_test::MakeTempDir("titan-blob-corrupt");
  ASSERT_TRUE(!dir.empty());
  const std::string path = dir + "/blob-7.titan";

  BlobFileOptions options;
  options.block_payload_target = 128;
  options.sync_on_finish = false;
  std::unique_ptr<BlobFileWriter> writer;
  ASSERT_STATUS_OK(BlobFileWriter::Create(path, 7, options, &writer));
  BlobIndex target_index;
  for (int i = 0; i < 40; ++i) {
    BlobIndex index;
    const std::string key = "k" + std::to_string(i);
    const std::string value =
        PaddedValue('M', static_cast<std::size_t>(100 + i));
    ASSERT_STATUS_OK(writer->Add(key, value, &index));
    if (i == 10) {
      target_index = index;
    }
  }
  ASSERT_STATUS_OK(writer->Finish());

  // Flip a payload byte inside the target record.
  {
    FILE* file = std::fopen(path.c_str(), "r+b");
    ASSERT_TRUE(file != nullptr);
    const long flip_offset =
        static_cast<long>(target_index.offset + 12);  // inside value
    ASSERT_EQ(std::fseek(file, flip_offset, SEEK_SET), 0);
    int byte = std::fgetc(file);
    ASSERT_TRUE(byte != EOF);
    ASSERT_EQ(std::fseek(file, flip_offset, SEEK_SET), 0);
    ASSERT_EQ(std::fputc(byte ^ 0x01, file), byte ^ 0x01);
    ASSERT_EQ(std::fclose(file), 0);
  }

  std::unique_ptr<BlobFileReader> reader;
  ASSERT_STATUS_OK(BlobFileReader::Open(path, &reader));
  BlobRecord record;
  const Status corrupted = reader->ReadRecord(target_index, &record);
  ASSERT_FALSE(corrupted.ok());

  // A full scan must surface the block/record CRC failure as well.
  bool saw_error = false;
  Status scan_status = reader->Scan([](const BlobRecord&) { return true; });
  if (!scan_status.ok()) {
    saw_error = true;
  }
  ASSERT_TRUE(saw_error);

  titan_test::RemoveAll(dir);
}

TEST(BlobFileRejectsBadIndexAndMissingFile) {
  const std::string dir = titan_test::MakeTempDir("titan-blob-missing");
  ASSERT_TRUE(!dir.empty());
  const std::string path = dir + "/blob-9.titan";

  BlobFileOptions options;
  options.sync_on_finish = false;
  std::unique_ptr<BlobFileWriter> writer;
  ASSERT_STATUS_OK(BlobFileWriter::Create(path, 9, options, &writer));
  BlobIndex index;
  ASSERT_STATUS_OK(writer->Add("k", "v", &index));
  ASSERT_STATUS_OK(writer->Finish());

  std::unique_ptr<BlobFileReader> reader;
  ASSERT_STATUS_OK(BlobFileReader::Open(path, &reader));

  BlobRecord record;
  BlobIndex wrong_file{999, index.offset, index.size};
  ASSERT_FALSE(reader->ReadRecord(wrong_file, &record).ok());

  BlobIndex out_of_range{9, reader->file_size() + 10, 16};
  ASSERT_FALSE(reader->ReadRecord(out_of_range, &record).ok());

  BlobIndex bad_size{9, index.offset, index.size + 5};
  ASSERT_FALSE(reader->ReadRecord(bad_size, &record).ok());

  std::unique_ptr<BlobFileReader> missing;
  ASSERT_FALSE(BlobFileReader::Open(dir + "/does-not-exist.titan", &missing)
                   .ok());

  titan_test::RemoveAll(dir);
}
