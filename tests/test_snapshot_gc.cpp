#include "test_util.hpp"

namespace mini_blobdb {

namespace {

std::string Payload(std::size_t size, char marker) {
  return std::string(size, marker);
}

}  // namespace

TEST_CASE(SnapshotKeepsOverwrittenOldBlobFileAlive) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.garbage_collection_force_threshold = 0.0;
  options.garbage_collection_age_cutoff = 1.0;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  // v1 lands in blob file 1.
  EXPECT_OK(engine.Put("key", Payload(4096, 'a')));
  KVReadResult v1_index;
  EXPECT_OK(engine.GetIndex("key", &v1_index));
  const std::uint64_t old_file = v1_index.index.blob_file_number;
  EXPECT_EQ(old_file, 1ULL);

  // Pinned snapshot before the overwrite.
  Snapshot snapshot = engine.GetSnapshot();
  const std::uint64_t snapshot_seq = snapshot.seq();

  // v2 lands in a fresh blob file and makes v1 garbage.
  EXPECT_OK(engine.Put("key", Payload(4096, 'b')));
  EXPECT_OK(engine.blob_db().SealActiveFileForTest());
  EXPECT_OK(engine.Compact());

  EXPECT_TRUE(engine.blob_db().BlobFileExists(old_file));
  EXPECT_TRUE(engine.IsBlobFilePinned(old_file));

  // The old value remains readable through the snapshot while the newest
  // read returns the overwritten value.
  std::string old_value;
  EXPECT_OK(engine.Get("key", &old_value, &snapshot));
  EXPECT_EQ(old_value, Payload(4096, 'a'));

  std::string new_value;
  EXPECT_OK(engine.Get("key", &new_value));
  EXPECT_EQ(new_value, Payload(4096, 'b'));
  EXPECT_EQ(snapshot_seq, snapshot.seq());

  // Releasing the snapshot allows deferred physical eviction.
  snapshot.Reset();
  EXPECT_OK(engine.blob_db().ReconsiderPendingDeletions());
  // A fresh GC now that no snapshot pins the old file.
  EXPECT_OK(engine.RunGarbageCollection());
  EXPECT_FALSE(engine.blob_db().BlobFileExists(old_file));
}

TEST_CASE(MultipleSnapshotsDelayEvictionUntilLastRelease) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.garbage_collection_age_cutoff = 1.0;
  options.garbage_collection_force_threshold = 0.0;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("key", Payload(2048, 'a')));
  Snapshot first = engine.GetSnapshot();

  EXPECT_OK(engine.Put("key", Payload(2048, 'b')));
  Snapshot second = engine.GetSnapshot();

  EXPECT_OK(engine.Put("key", Payload(2048, 'c')));
  EXPECT_OK(engine.blob_db().SealActiveFileForTest());
  EXPECT_OK(engine.Compact());

  // At least one original blob file must remain for the oldest snapshot.
  EXPECT_TRUE(engine.blob_db().OldestSnapshotSeq() > 0);

  std::string value;
  EXPECT_OK(engine.Get("key", &value, &first));
  EXPECT_EQ(value, Payload(2048, 'a'));
  std::string second_value;
  EXPECT_OK(engine.Get("key", &second_value, &second));
  EXPECT_EQ(second_value, Payload(2048, 'b'));

  // Releasing the oldest snapshot recomputes the pin set: the second
  // snapshot now becomes the oldest and keeps its own backing file alive.
  first.Reset();
  EXPECT_OK(engine.blob_db().ReconsiderPendingDeletions());
  EXPECT_OK(engine.Compact());

  std::string still_visible;
  EXPECT_OK(engine.Get("key", &still_visible, &second));
  EXPECT_EQ(still_visible, Payload(2048, 'b'));

  second.Reset();
  EXPECT_OK(engine.blob_db().ReconsiderPendingDeletions());
  EXPECT_OK(engine.RunGarbageCollection());
}

TEST_CASE(SnapshotAfterGcSeesOnlyNewPointers) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.garbage_collection_age_cutoff = 1.0;
  options.garbage_collection_force_threshold = 0.0;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("key", Payload(4096, 'x')));
  KVReadResult before;
  EXPECT_OK(engine.GetIndex("key", &before));
  const std::uint64_t first_file = before.index.blob_file_number;

  // No snapshot: overwrite + GC may physically reclaim the old file.
  EXPECT_OK(engine.Put("key", Payload(4096, 'y')));
  EXPECT_OK(engine.blob_db().SealActiveFileForTest());
  EXPECT_OK(engine.Compact());
  EXPECT_FALSE(engine.blob_db().BlobFileExists(first_file));

  Snapshot snapshot = engine.GetSnapshot();
  std::string value;
  EXPECT_OK(engine.Get("key", &value, &snapshot));
  EXPECT_EQ(value, Payload(4096, 'y'));
}

TEST_CASE(PinnedFileSurvivesRepeatedGcCycles) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.garbage_collection_age_cutoff = 1.0;
  options.garbage_collection_force_threshold = 0.0;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("key", Payload(4096, 'a')));
  Snapshot snapshot = engine.GetSnapshot();

  for (int round = 0; round < 3; ++round) {
    EXPECT_OK(engine.Put("key", Payload(4096,
                                        static_cast<char>('b' + round))));
    EXPECT_OK(engine.blob_db().SealActiveFileForTest());
    EXPECT_OK(engine.Compact());
  }

  std::string value;
  EXPECT_OK(engine.Get("key", &value, &snapshot));
  EXPECT_EQ(value, Payload(4096, 'a'));

  snapshot.Reset();
  EXPECT_OK(engine.blob_db().ReconsiderPendingDeletions());
}

TEST_CASE(SnapshotMoveSemanticsDoNotPrematurelyRelease) {
  test::TempDir dir;
  BlobDBOptions options;
  options.min_blob_size = 16;
  options.garbage_collection_age_cutoff = 1.0;
  options.garbage_collection_force_threshold = 0.0;
  KVEngine engine;
  EXPECT_OK(engine.Open(dir.str(), options));

  EXPECT_OK(engine.Put("key", Payload(4096, 'a')));
  Snapshot original = engine.GetSnapshot();
  Snapshot moved = std::move(original);
  EXPECT_FALSE(original.valid());
  EXPECT_TRUE(moved.valid());

  EXPECT_OK(engine.Put("key", Payload(4096, 'b')));
  EXPECT_OK(engine.blob_db().SealActiveFileForTest());
  EXPECT_OK(engine.Compact());

  std::string value;
  EXPECT_OK(engine.Get("key", &value, &moved));
  EXPECT_EQ(value, Payload(4096, 'a'));

  moved.Reset();
  EXPECT_OK(engine.blob_db().ReconsiderPendingDeletions());
}

}  // namespace mini_blobdb
