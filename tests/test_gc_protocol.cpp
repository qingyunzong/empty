#include <atomic>
#include <cstdio>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "titan/titan_engine.h"
#include "test_framework.h"
#include "test_util.h"

using namespace titan;

namespace {

TitanOptions MakeTestOptions(const std::string& directory) {
  TitanOptions options;
  options.blob_directory = directory;
  options.blob_threshold = 1;  // Every value is separated.
  options.max_blob_file_size = 1 << 20;
  options.block_payload_target = 4096;
  options.sync_blob_files_on_finish = false;
  options.gc.batch.min_discard_ratio = 0.0;
  options.gc.batch.min_gc_batch_size = 0;
  options.gc.batch.max_gc_batch_size = 1ULL << 30;
  return options;
}

std::string Padded(std::string_view tag, std::size_t size) {
  std::string value(tag);
  while (value.size() < size) {
    value.push_back('x');
  }
  value.resize(size);
  return value;
}

BlobIndex FindIndex(TitanEngine& engine, const std::string& key) {
  for (const auto& [entry_key, entry] : engine.lsm().Entries()) {
    if (entry_key != key || entry.deleted) {
      continue;
    }
    bool is_blob = false;
    std::string inline_value;
    BlobIndex index;
    Status status =
        DecodeLsmValue(entry.encoded, &is_blob, &inline_value, &index);
    if (status.ok() && is_blob) {
      return index;
    }
  }
  return BlobIndex{};
}

// Populate `keys` with large values and generate discardable traffic so the
// single sealed BlobFile crosses the GC ratio threshold.
void PopulateAndAge(TitanEngine& engine, const std::vector<std::string>& keys,
                    std::size_t value_size) {
  for (const std::string& key : keys) {
    ASSERT_STATUS_OK(engine.Put(key, Padded("v0-" + key + "-", value_size)));
  }
  ASSERT_STATUS_OK(engine.FlushBlobFiles());
  for (const std::string& key : keys) {
    ASSERT_STATUS_OK(engine.Put(key, Padded("v1-" + key + "-", value_size)));
  }
  engine.RunCompaction();
}

// Build one sealed BlobFile containing a mixed generation: every key has a v0
// record; all keys except `victim` are then overwritten with v1 records that
// append into the same file (file stays under the size cap). Compaction
// accounts the 23 superseded v0 records as discardable, while the victim's
// v0 record and the v1 records remain the current LSM pointers.
void PopulateMixedGeneration(TitanEngine& engine,
                            const std::vector<std::string>& keys,
                            const std::string& victim,
                            std::size_t value_size) {
  for (const std::string& key : keys) {
    ASSERT_STATUS_OK(engine.Put(key, Padded("v0-" + key + "-", value_size)));
  }
  for (const std::string& key : keys) {
    if (key == victim) {
      continue;
    }
    ASSERT_STATUS_OK(engine.Put(key, Padded("v1-" + key + "-", value_size)));
  }
  ASSERT_STATUS_OK(engine.FlushBlobFiles());
  engine.RunCompaction();
}

std::shared_ptr<BlobFileReader> PointReader(TitanEngine& engine,
                                            uint64_t file_number) {
  return engine.blobs().GetCachedReader(file_number);
}

}  // namespace

TEST(OptimisticCasPrimitiveMismatchAndSwap) {
  const std::string dir = titan_test::MakeTempDir("titan-cas");
  ASSERT_TRUE(!dir.empty());
  TitanEngine engine(MakeTestOptions(dir + "/data"));
  ASSERT_STATUS_OK(engine.Open());

  ASSERT_STATUS_OK(engine.Put("k1", Padded("value-one", 128)));
  const BlobIndex old_index = FindIndex(engine, "k1");
  ASSERT_TRUE(old_index.file_number != 0);

  std::shared_ptr<BlobFileReader> reader =
      PointReader(engine, old_index.file_number);
  ASSERT_TRUE(reader != nullptr);
  BlobRecord record;
  ASSERT_STATUS_OK(reader->ReadRecord(old_index, &record));

  BlobIndex rewritten_index;
  ASSERT_STATUS_OK(
      engine.blobs().WriteRecord("k1", record.value, &rewritten_index));

  // A concurrent overwrite lands before the write-back CAS.
  ASSERT_STATUS_OK(engine.Put("k1", Padded("value-two-NEWER", 128)));
  ASSERT_EQ(engine.lsm().CompareAndSwapBlobIndex("k1", old_index,
                                                 rewritten_index),
            CasBlobResult::kMismatch);

  std::string current;
  ASSERT_STATUS_OK(engine.Get("k1", &current));
  ASSERT_EQ(current, Padded("value-two-NEWER", 128));

  // A delete also invalidates the expected pointer.
  ASSERT_STATUS_OK(engine.Delete("k1"));
  ASSERT_EQ(engine.lsm().CompareAndSwapBlobIndex("k1", old_index,
                                                 rewritten_index),
            CasBlobResult::kMismatch);
  ASSERT_FALSE(engine.Get("k1", &current).ok());

  // Clean CAS path relocates the pointer and preserves the value.
  ASSERT_STATUS_OK(engine.Put("k2", Padded("value-two-key", 128)));
  const BlobIndex index_a = FindIndex(engine, "k2");
  BlobIndex index_b;
  ASSERT_STATUS_OK(engine.blobs().WriteRecord("k2", "relocated-value",
                                             &index_b));
  ASSERT_EQ(engine.lsm().CompareAndSwapBlobIndex("k2", index_a, index_b),
            CasBlobResult::kSwapped);
  ASSERT_EQ(FindIndex(engine, "k2"), index_b);
  std::string relocated;
  ASSERT_STATUS_OK(engine.Get("k2", &relocated));
  ASSERT_EQ(relocated, "relocated-value");
  ASSERT_EQ(engine.lsm().CompareAndSwapBlobIndex("k2", index_a, index_b),
            CasBlobResult::kMismatch);

  titan_test::RemoveAll(dir);
}

TEST(GcSkipsKeyOverwrittenDuringScanNoZombie) {
  const std::string dir = titan_test::MakeTempDir("titan-race-scan");
  ASSERT_TRUE(!dir.empty());
  TitanEngine engine(MakeTestOptions(dir + "/data"));
  ASSERT_STATUS_OK(engine.Open());

  std::vector<std::string> keys;
  for (int i = 0; i < 24; ++i) {
    keys.push_back("race-key-" + std::to_string(i));
  }
  const std::string victim = "race-key-7";
  const std::string newer_value = Padded("concurrent-overwrite", 512);
  PopulateMixedGeneration(engine, keys, victim, 512);

  std::atomic<int> hook_fires{0};
  engine.gc().SetRecordHook([&](const BlobRecord& record) {
    if (record.key == victim) {
      ++hook_fires;
      // Simulate a concurrent upper-layer overwrite while GC is scanning.
      ASSERT_STATUS_OK(engine.Put(victim, newer_value));
    }
  });

  GcRunReport report = engine.RunGcOnce();
  ASSERT_STATUS_OK(report.status);
  ASSERT_TRUE(hook_fires.load() == 1);
  // 24 v0 records + 23 live v1 records share the selected file.
  ASSERT_EQ(report.scanned_records, 47U);
  ASSERT_EQ(report.stale_records, 24U);  // 23 superseded v0 + hooked victim
  ASSERT_EQ(report.cas_succeeded, 23U);  // the v1 records stay live

  std::string value;
  ASSERT_STATUS_OK(engine.Get(victim, &value));
  ASSERT_EQ(value, newer_value);
  ASSERT_STATUS_OK(engine.VerifyAllBlobPointers());

  // The aged file was processed and reclaimed; the victim's new pointer is
  // intact and never pointed at the GC rewrite of the old record.
  ASSERT_EQ(engine.GetStats().gc_pending_cleanup, 0U);
  ASSERT_TRUE(report.deleted_files.size() >= 1U);
  titan_test::RemoveAll(dir);
}

TEST(GcCasConflictSkipsWriteBackAndPreventsResurrection) {
  const std::string dir = titan_test::MakeTempDir("titan-race-cas");
  ASSERT_TRUE(!dir.empty());
  TitanEngine engine(MakeTestOptions(dir + "/data"));
  ASSERT_STATUS_OK(engine.Open());

  std::vector<std::string> keys;
  for (int i = 0; i < 24; ++i) {
    keys.push_back("cas-key-" + std::to_string(i));
  }
  const std::string victim = "cas-key-3";
  const std::string concurrent_value = Padded("after-rewrite-update", 600);
  PopulateMixedGeneration(engine, keys, victim, 512);

  std::atomic<int> hook_fires{0};
  engine.gc().SetPreCasHook(
      [&](const std::string& key, const BlobIndex& /*old_index*/,
          const BlobIndex& /*new_index*/) {
        if (key == victim) {
          ++hook_fires;
          // The GC rewrite is done; a concurrent update commits before CAS.
          ASSERT_STATUS_OK(engine.Put(victim, concurrent_value));
        }
      });

  GcRunReport report = engine.RunGcOnce();
  ASSERT_STATUS_OK(report.status);
  ASSERT_EQ(hook_fires.load(), 1);
  ASSERT_TRUE(report.cas_conflicts >= 1U);
  ASSERT_EQ(report.cas_succeeded, 23U);  // other live v1 records relocated

  std::string value;
  ASSERT_STATUS_OK(engine.Get(victim, &value));
  ASSERT_EQ(value, concurrent_value);
  ASSERT_STATUS_OK(engine.VerifyAllBlobPointers());

  // The losing GC rewrite must not be installed: current index is the
  // concurrent write's pointer, distinct from any GC-produced pointer.
  const BlobIndex current = FindIndex(engine, victim);
  ASSERT_TRUE(current.file_number != 0);
  ASSERT_EQ(engine.GetStats().gc_pending_cleanup, 0U);
  titan_test::RemoveAll(dir);
}

TEST(SnapshotPinsFilesFromSelectionThroughCleanup) {
  const std::string dir = titan_test::MakeTempDir("titan-snapshot");
  ASSERT_TRUE(!dir.empty());
  TitanOptions options = MakeTestOptions(dir + "/data");
  options.gc.batch.min_discard_ratio = 0.5;
  TitanEngine engine(options);
  ASSERT_STATUS_OK(engine.Open());

  std::vector<std::string> keys;
  for (int i = 0; i < 20; ++i) {
    keys.push_back("snap-key-" + std::to_string(i));
  }
  PopulateAndAge(engine, keys, 700);
  uint64_t aged_file = 0;
  double best_ratio = -1.0;
  for (const FileGcInfo& info : engine.discard_stats().Snapshot()) {
    if (info.discardable_ratio() > best_ratio) {
      best_ratio = info.discardable_ratio();
      aged_file = info.file_number;
    }
  }
  ASSERT_TRUE(aged_file != 0);
  ASSERT_TRUE(engine.blobs().HasFile(aged_file));

  // A snapshot acquired before GC excludes the pinned file from selection.
  const uint64_t snapshot = engine.AcquireSnapshot();
  ASSERT_EQ(engine.ActiveSnapshotCount(), 1U);
  GcRunReport blocked = engine.RunGcOnce();
  ASSERT_TRUE(blocked.selected_files.empty());
  ASSERT_TRUE(engine.blobs().HasFile(aged_file));

  // A snapshot acquired while the file is being processed defers physical
  // deletion until release (injected via the scan hook).
  uint64_t mid_snapshot = 0;
  engine.gc().SetRecordHook([&](const BlobRecord& record) {
    if (record.key == keys[0] && mid_snapshot == 0) {
      mid_snapshot = engine.AcquireSnapshot();
    }
  });
  engine.ReleaseSnapshot(snapshot);
  GcRunReport deferred = engine.RunGcOnce();
  ASSERT_STATUS_OK(deferred.status);
  ASSERT_TRUE(!deferred.deferred_files.empty() ||
              !deferred.selected_files.empty());
  ASSERT_TRUE(engine.blobs().HasFile(aged_file));

  // Readers using the pinned snapshot can still resolve live pointers.
  std::string value;
  ASSERT_STATUS_OK(engine.Get(keys[19], &value));

  engine.ReleaseSnapshot(mid_snapshot);
  GcRunReport cleaned = engine.RunGcOnce();
  ASSERT_STATUS_OK(cleaned.status);
  ASSERT_EQ(engine.GetStats().gc_pending_cleanup, 0U);
  ASSERT_FALSE(engine.blobs().HasFile(aged_file));
  ASSERT_STATUS_OK(engine.VerifyAllBlobPointers());

  titan_test::RemoveAll(dir);
}

TEST(GcConvergenceReclaimsSpaceAndKeepsPointersValid) {
  const std::string dir = titan_test::MakeTempDir("titan-converge");
  ASSERT_TRUE(!dir.empty());
  TitanOptions options = MakeTestOptions(dir + "/data");
  options.max_blob_file_size = 64U * 1024U;
  options.gc.batch.min_discard_ratio = 0.3;
  TitanEngine engine(options);
  ASSERT_STATUS_OK(engine.Open());

  constexpr int kKeyCount = 60;
  std::vector<std::string> keys;
  std::map<std::string, std::string> latest;
  for (int i = 0; i < kKeyCount; ++i) {
    keys.push_back("conv-key-" + std::to_string(i));
  }
  for (int round = 0; round < 6; ++round) {
    for (int i = 0; i < kKeyCount; ++i) {
      const auto key_index = static_cast<std::size_t>(i);
      const std::string value =
          Padded("r" + std::to_string(round) + "-k" + std::to_string(i),
                 static_cast<std::size_t>(520 + (i % 97)));
      ASSERT_STATUS_OK(engine.Put(keys[key_index], value));
      latest[keys[key_index]] = value;
    }
    engine.RunCompaction();
    GcRunReport round_report = engine.RunGcOnce();
    ASSERT_STATUS_OK(round_report.status);
  }
  for (int i = 0; i < 10; ++i) {
    const auto key_index = static_cast<std::size_t>(i);
    ASSERT_STATUS_OK(engine.Delete(keys[key_index]));
    latest.erase(keys[key_index]);
  }
  ASSERT_STATUS_OK(engine.FlushBlobFiles());
  GcRunReport final_report = engine.RunGcToConvergence(500);
  ASSERT_STATUS_OK(final_report.status);
  ASSERT_STATUS_OK(engine.FlushBlobFiles());
  engine.RunCompaction();
  engine.RunGcToConvergence(500);

  std::size_t checked = 0;
  ASSERT_STATUS_OK(engine.VerifyAllBlobPointers(&checked));
  ASSERT_TRUE(checked >= static_cast<std::size_t>(kKeyCount - 10));

  for (const auto& [key, expected_value] : latest) {
    std::string actual;
    ASSERT_STATUS_OK(engine.Get(key, &actual));
    ASSERT_EQ(actual, expected_value);
  }
  for (int i = 0; i < 10; ++i) {
    std::string actual;
    ASSERT_FALSE(engine.Get(keys[static_cast<std::size_t>(i)], &actual).ok());
  }

  const uint64_t created = engine.blobs().created_bytes_total();
  const uint64_t reclaimed = engine.blobs().reclaimed_bytes_total();
  ASSERT_TRUE(created > 0);
  const double recovery =
      static_cast<double>(reclaimed) / static_cast<double>(created);
  std::fprintf(stderr, "[convergence] created=%llu reclaimed=%llu "
                       "recovery=%.3f files=%zu\n",
               static_cast<unsigned long long>(created),
               static_cast<unsigned long long>(reclaimed), recovery,
               engine.blobs().file_count());
  ASSERT_TRUE(recovery >= 0.70);

  titan_test::RemoveAll(dir);
}
