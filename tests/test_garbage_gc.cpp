#include "test_util.hpp"

namespace mini_blobdb {

namespace {

std::string Blob(std::size_t size, char fill) {
  return std::string(size, fill);
}

}  // namespace

TEST_CASE(GarbageLedgerAccumulatesOverwriteAndDelete) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.enable_garbage_collection = false;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("a", Blob(1024, '1')));
  EXPECT_OK(engine.Put("b", Blob(1024, '2')));
  KVReadResult first;
  EXPECT_OK(engine.GetIndex("a", &first));
  const std::uint64_t file = first.index.blob_file_number;

  EXPECT_OK(engine.Put("a", Blob(1024, '3')));  // overwrite
  EXPECT_OK(engine.Delete("b"));                // tombstone

  EXPECT_OK(engine.Compact());
  const GarbageStats stats = engine.blob_db().GetGarbageStats(file);
  EXPECT_EQ(stats.garbage_count, 2ULL);
  EXPECT_TRUE(stats.garbage_bytes >= 1024ULL);
}

TEST_CASE(GarbageLedgerRollbackOnCompactionFailure) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.enable_garbage_collection = false;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("a", Blob(2048, 'a')));
  EXPECT_OK(engine.Put("b", Blob(2048, 'b')));
  const std::size_t versions_before = engine.VersionCount();

  EXPECT_OK(engine.Put("a", Blob(2048, 'c')));
  engine.SetFailNextCompaction(true);
  EXPECT_STATUS(StatusCode::kAborted, engine.Compact());

  // Ledger untouched and the version map unchanged after rollback.
  const auto all = engine.blob_db().GetAllGarbageStats();
  EXPECT_TRUE(all.empty());
  EXPECT_EQ(engine.VersionCount(), versions_before + 1);

  // A subsequent successful compaction applies exactly the real deltas once.
  EXPECT_OK(engine.Compact());
  const auto after = engine.blob_db().GetAllGarbageStats();
  EXPECT_EQ(after.size(), 1ULL);
  EXPECT_EQ(after.begin()->second.garbage_count, 1ULL);
}

TEST_CASE(ManualGarbageTransactionRollbackDiscardsDeltas) {
  test::TempDir dir;
  BlobDBOptions options;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  engine.blob_db().BeginGarbageTransaction();
  engine.blob_db().AddGarbage(1, 3, 300);
  engine.blob_db().AddGarbage(1, 2, 200);
  EXPECT_OK(engine.blob_db().RollbackGarbage());
  EXPECT_EQ(engine.blob_db().GetGarbageStats(1).garbage_count, 0ULL);

  engine.blob_db().BeginGarbageTransaction();
  engine.blob_db().AddGarbage(1, 4, 400);
  EXPECT_OK(engine.blob_db().CommitGarbage());
  const GarbageStats stats = engine.blob_db().GetGarbageStats(1);
  EXPECT_EQ(stats.garbage_count, 4ULL);
  EXPECT_EQ(stats.garbage_bytes, 400ULL);
}

TEST_CASE(ForceThresholdTriggersRecompactionAndReclamation) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.blob_file_size_limit = 4ULL * 1024ULL * 1024ULL;
  options.garbage_collection_force_threshold = 0.5;
  options.garbage_collection_age_cutoff = 0.0;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  // Two large records fill one sealed blob file.
  EXPECT_OK(engine.Put("keep", Blob(8192, 'k')));
  EXPECT_OK(engine.Put("drop", Blob(8192, 'd')));
  KVReadResult kept;
  EXPECT_OK(engine.GetIndex("keep", &kept));
  const std::uint64_t source_file = kept.index.blob_file_number;

  // Delete one record, then seal the source file by forcing a rollover.
  EXPECT_OK(engine.Delete("drop"));
  EXPECT_OK(engine.Put("seal", Blob(16 * 1024, 's')));
  EXPECT_OK(engine.blob_db().SealActiveFileForTest());

  EXPECT_OK(engine.Compact());

  // The old file exceeded the 50% force threshold and was rewritten.
  EXPECT_FALSE(engine.blob_db().BlobFileExists(source_file));

  KVReadResult relocated;
  EXPECT_OK(engine.GetIndex("keep", &relocated));
  EXPECT_TRUE(relocated.index.blob_file_number != source_file);

  std::string value;
  EXPECT_OK(engine.Get("keep", &value));
  EXPECT_EQ(value, Blob(8192, 'k'));
  EXPECT_STATUS(StatusCode::kNotFound, engine.Get("drop", &value));
}

TEST_CASE(AgeCutoffSelectsOldestFilesOnly) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.blob_file_size_limit = 4096;
  options.garbage_collection_force_threshold = 1.0;  // never force
  options.garbage_collection_age_cutoff = 0.34;
  options.enable_garbage_collection = false;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  // Generate several sealed files.
  for (int i = 0; i < 4; ++i) {
    EXPECT_OK(engine.Put("key" + std::to_string(i),
                         Blob(8192, static_cast<char>('a' + i))));
  }
  const std::vector<BlobFileInfo> files_before =
      engine.blob_db().ListBlobFiles();
  EXPECT_TRUE(files_before.size() >= 4);

  // Make the oldest file garbage-rich without touching the newer ones.
  EXPECT_OK(engine.Delete("key0"));
  EXPECT_OK(engine.Compact());

  const std::vector<std::uint64_t> candidates =
      engine.blob_db().PickGCCandidates();
  EXPECT_TRUE(!candidates.empty());
  // Oldest-first ordering.
  for (std::size_t i = 1; i < candidates.size(); ++i) {
    EXPECT_TRUE(candidates[i - 1] < candidates[i]);
  }
  EXPECT_EQ(candidates.front(), 1ULL);
}

TEST_CASE(AutomaticGcRunsAfterCompaction) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.blob_file_size_limit = 2ULL * 1024ULL * 1024ULL;
  options.garbage_collection_force_threshold = 0.25;
  options.garbage_collection_age_cutoff = 1.0;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("a", Blob(4096, 'a')));
  EXPECT_OK(engine.Put("b", Blob(4096, 'b')));
  KVReadResult index;
  EXPECT_OK(engine.GetIndex("a", &index));
  const std::uint64_t old_file = index.index.blob_file_number;

  EXPECT_OK(engine.Delete("b"));
  EXPECT_OK(engine.Put("c", Blob(16 * 1024, 'c')));  // seals old file
  EXPECT_OK(engine.blob_db().SealActiveFileForTest());
  EXPECT_OK(engine.Compact());                         // auto GC

  EXPECT_FALSE(engine.blob_db().BlobFileExists(old_file));
  std::string value;
  EXPECT_OK(engine.Get("a", &value));
  EXPECT_EQ(value, Blob(4096, 'a'));
}

TEST_CASE(ExpiredBlobGarbageIsCountedDuringCompaction) {
  test::TempDir dir;
  auto clock_owner = std::make_unique<test::FakeClock>(100000ULL);
  test::FakeClock* clock = clock_owner.get();
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.enable_garbage_collection = false;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options, std::move(clock_owner)));

  EXPECT_OK(engine.Put("temp", Blob(2048, 't'), 1000));
  KVReadResult index;
  EXPECT_OK(engine.GetIndex("temp", &index));
  const std::uint64_t file = index.index.blob_file_number;

  // Compact before expiry: the live record must be retained.
  EXPECT_OK(engine.Compact());
  EXPECT_EQ(engine.blob_db().GetGarbageStats(file).garbage_count, 0ULL);

  // Advance the clock past expiration and compact again.
  clock->Set(200000ULL);
  std::string expired_value;
  EXPECT_STATUS(StatusCode::kNotFound,
                engine.Get("temp", &expired_value));
  EXPECT_OK(engine.Compact());
  EXPECT_EQ(engine.blob_db().GetGarbageStats(file).garbage_count,
            1ULL);
}

TEST_CASE(GcRelocationUpdatesLsmPointers) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.blob_file_size_limit = 64ULL * 1024ULL;
  options.garbage_collection_force_threshold = 0.0;
  options.garbage_collection_age_cutoff = 1.0;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("survivor", Blob(8192, 'z')));
  KVReadResult before;
  EXPECT_OK(engine.GetIndex("survivor", &before));
  const std::uint64_t source = before.index.blob_file_number;

  // Create garbage and seal the source file.
  EXPECT_OK(engine.Put("victim", Blob(8192, 'v')));
  EXPECT_OK(engine.Delete("victim"));
  EXPECT_OK(engine.Put("sealer", Blob(128ULL * 1024, 'x')));
  EXPECT_OK(engine.blob_db().SealActiveFileForTest());

  EXPECT_OK(engine.Compact());
  KVReadResult after;
  EXPECT_OK(engine.GetIndex("survivor", &after));
  EXPECT_TRUE(after.index.blob_file_number != source);
  EXPECT_TRUE(after.index.offset != before.index.offset ||
              after.index.blob_file_number != source);

  std::string value;
  EXPECT_OK(engine.Get("survivor", &value));
  EXPECT_EQ(value, Blob(8192, 'z'));
}

}  // namespace mini_blobdb
