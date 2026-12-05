#include <fstream>

#include "test_util.hpp"

namespace mini_blobdb {

namespace {

std::string MakePattern(std::size_t size, char seed) {
  std::string value(size, '\0');
  for (std::size_t i = 0; i < size; ++i) {
    value[i] = static_cast<char>(
        (static_cast<unsigned char>(seed) + (i % 17)) & 0xFF);
  }
  return value;
}

std::string MakeCompressible(std::size_t size) {
  std::string value;
  value.reserve(size);
  const char* phrase = "blobdb-separated-storage-";
  while (value.size() < size) {
    value.append(phrase);
  }
  value.resize(size);
  return value;
}

}  // namespace

TEST_CASE(RoundtripInlineValuesStayInLsm) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 32;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("small", "tiny"));
  KVReadResult result;
  EXPECT_OK(engine.GetIndex("small", &result));
  EXPECT_FALSE(result.index.IsExternal());
  EXPECT_EQ(result.index.type, BlobIndexType::kInline);

  std::string value;
  EXPECT_OK(engine.Get("small", &value));
  EXPECT_EQ(value, std::string("tiny"));
}

TEST_CASE(RoundtripLargeValueIsSeparated) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 32;
  options.blob_file_size_limit = 1ULL << 20;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  const std::string large = MakePattern(64 * 1024, 'a');
  EXPECT_OK(engine.Put("large", large));

  KVReadResult result;
  EXPECT_OK(engine.GetIndex("large", &result));
  EXPECT_TRUE(result.index.IsExternal());
  EXPECT_EQ(result.index.blob_file_number, 1ULL);
  EXPECT_EQ(result.index.size, static_cast<std::uint64_t>(large.size()));
  EXPECT_TRUE(result.index.crc != 0);

  std::string read_back;
  EXPECT_OK(engine.Get("large", &read_back));
  EXPECT_EQ(read_back, large);
}

TEST_CASE(RoundtripMultiMegabyteAcrossBlobFiles) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 64;
  options.blob_file_size_limit = 512ULL * 1024ULL;  // 512 KiB.
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  // Several large values across multiple records force file rollover; a
  // single record intentionally never splits mid-payload.
  for (int i = 0; i < 8; ++i) {
    EXPECT_OK(engine.Put("key" + std::to_string(i),
                         MakePattern(512 * 1024, static_cast<char>('a' + i))));
  }

  const auto files = engine.blob_db().ListBlobFiles();
  EXPECT_TRUE(files.size() >= 7);

  for (int i = 0; i < 8; ++i) {
    std::string read_back;
    EXPECT_OK(engine.Get("key" + std::to_string(i), &read_back));
    EXPECT_EQ(read_back,
              MakePattern(512 * 1024, static_cast<char>('a' + i)));
  }
}

TEST_CASE(RoundtripCompressedBlob) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 32;
  options.compression = CompressionType::kLz77;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  const std::string value = MakeCompressible(128 * 1024);
  EXPECT_OK(engine.Put("compressed", value));

  KVReadResult result;
  EXPECT_OK(engine.GetIndex("compressed", &result));
  EXPECT_TRUE(result.index.IsExternal());
  EXPECT_EQ(result.index.compression, CompressionType::kLz77);
  EXPECT_TRUE(result.index.size < value.size());

  std::string read_back;
  EXPECT_OK(engine.Get("compressed", &read_back));
  EXPECT_EQ(read_back, value);
}

TEST_CASE(RoundtripCompressionHandlesIncompressibleData) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.compression = CompressionType::kLz77;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  // Pseudo-random, effectively incompressible bytes must still round-trip.
  std::string value(4096, '\0');
  std::uint32_t state = 0x12345678U;
  for (char& byte : value) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    byte = static_cast<char>(state & 0xFFU);
  }
  EXPECT_OK(engine.Put("random", value));
  std::string read_back;
  EXPECT_OK(engine.Get("random", &read_back));
  EXPECT_EQ(read_back, value);
}

TEST_CASE(RoundtripInlineTtlExpirationMarker) {
  test::TempDir dir;
  auto clock = std::make_unique<test::FakeClock>(100000ULL);
  BlobDBOptions options;
  options.min_blob_size = 4096;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options, std::move(clock)));

  EXPECT_OK(engine.Put("ephemeral", "short-lived", 1000));
  KVReadResult result;
  EXPECT_OK(engine.GetIndex("ephemeral", &result));
  EXPECT_EQ(result.index.type, BlobIndexType::kInlineTTL);
  EXPECT_EQ(result.index.expiration, 101000ULL);

  std::string value;
  EXPECT_OK(engine.Get("ephemeral", &value));
  EXPECT_EQ(value, std::string("short-lived"));
}

TEST_CASE(RoundtripExternalTtlExpiration) {
  test::TempDir dir;
  auto clock = std::make_unique<test::FakeClock>(500000ULL);
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.enable_garbage_collection = false;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options, std::move(clock)));

  const std::string large = MakePattern(4096, 't');
  EXPECT_OK(engine.Put("dying", large, 5000));
  std::string value;
  EXPECT_OK(engine.Get("dying", &value));
  EXPECT_EQ(value, large);

  // Reopen with an advanced fake clock via a second engine on the same path.
  EXPECT_OK(engine.Close());
  auto later_clock = std::make_unique<test::FakeClock>(600000ULL);
  KVEngine reopened;
  EXPECT_OK(reopened.Open(dir.str(), options, std::move(later_clock)));
  EXPECT_STATUS(StatusCode::kNotFound, reopened.Get("dying", &value));
}

TEST_CASE(RoundtripBlobIndexEncodingIsStable) {
  BlobIndex blob = BlobIndex::MakeBlob(7, 12345, 6789, 0xDEADBEEFU,
                                       CompressionType::kLz77, 999);
  const std::string encoded = blob.Encode();
  BlobIndex decoded;
  EXPECT_OK(BlobIndex::Decode(encoded, &decoded));
  EXPECT_EQ(decoded.type, BlobIndexType::kBlob);
  EXPECT_EQ(decoded.blob_file_number, 7ULL);
  EXPECT_EQ(decoded.offset, 12345ULL);
  EXPECT_EQ(decoded.size, 6789ULL);
  EXPECT_EQ(decoded.crc, 0xDEADBEEFU);
  EXPECT_EQ(decoded.compression, CompressionType::kLz77);
  EXPECT_EQ(decoded.expiration, 999ULL);

  BlobIndex tombstone = BlobIndex::MakeDeletion(42);
  BlobIndex tombstone_decoded;
  EXPECT_OK(BlobIndex::Decode(tombstone.Encode(), &tombstone_decoded));
  EXPECT_EQ(tombstone_decoded.type, BlobIndexType::kDeletion);
  EXPECT_EQ(tombstone_decoded.expiration, 42ULL);

  EXPECT_STATUS(StatusCode::kCorruption,
                BlobIndex::Decode("garbage", &decoded));
}

TEST_CASE(RoundtripDeleteTombstoneHidesValue) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("k", MakePattern(1024, 'd')));
  EXPECT_OK(engine.Delete("k"));
  std::string value;
  EXPECT_STATUS(StatusCode::kNotFound, engine.Get("k", &value));
}

}  // namespace mini_blobdb
