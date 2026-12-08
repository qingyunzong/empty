#include "ttlstore/store.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace ttlstore;
using namespace std::chrono_literals;

namespace {

struct TestFailure : std::runtime_error {
  explicit TestFailure(const std::string& message) : std::runtime_error(message) {}
};

[[noreturn]] void fail(const char* expression, const char* file, int line,
                       const std::string& extra = {}) {
  std::ostringstream message;
  message << file << ':' << line << ": requirement failed: " << expression;
  if (!extra.empty()) {
    message << " (" << extra << ')';
  }
  throw TestFailure(message.str());
}

#define REQUIRE(expression)                                                    \
  do {                                                                         \
    if (!(expression)) {                                                       \
      fail(#expression, __FILE__, __LINE__);                                   \
    }                                                                          \
  } while (false)

#define REQUIRE_EQ(actual, expected)                                           \
  do {                                                                         \
    if (!((actual) == (expected))) {                                           \
      std::ostringstream check_extra_;                                         \
      check_extra_ << "actual=" << (actual) << ", expected=" << (expected);    \
      fail(#actual " == " #expected, __FILE__, __LINE__, check_extra_.str());  \
    }                                                                          \
  } while (false)

const char* tmp_root() {
  const char* value = std::getenv("TMPDIR");
  return value != nullptr && *value != '\0' ? value : ".ttlstore-test";
}

class TempDir {
 public:
  explicit TempDir(const std::string& name) {
    static std::atomic<std::uint64_t> counter{0};
    const auto base = fs::path(tmp_root());
    if (!fs::exists(base)) {
      fs::create_directories(base);
    }
    path_ = base / ("ttlstore-" + name + "-" + std::to_string(::getpid()) + "-" +
                    std::to_string(counter.fetch_add(1)));
    fs::remove_all(path_);
    fs::create_directories(path_);
  }

  ~TempDir() {
    std::error_code error;
    fs::remove_all(path_, error);
  }

  [[nodiscard]] const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

[[nodiscard]] std::vector<fs::path> directory_files(const fs::path& directory) {
  std::vector<fs::path> files;
  for (const auto& entry : fs::directory_iterator(directory)) {
    if (entry.is_regular_file()) {
      files.push_back(entry.path());
    }
  }
  return files;
}

[[nodiscard]] std::size_t count_segment_artifacts(const fs::path& directory) {
  std::size_t count = 0;
  for (const auto& entry : fs::directory_iterator(directory)) {
    const auto name = entry.path().filename().string();
    if (entry.is_regular_file() && name.starts_with("seg-") && name.ends_with(".dat")) {
      ++count;
    }
  }
  return count;
}

void require_no_temporary_files(const fs::path& directory) {
  for (const auto& entry : fs::directory_iterator(directory)) {
    const auto name = entry.path().filename().string();
    if (name.ends_with(".tmp")) {
      fail("no leftover .tmp artifact", __FILE__, __LINE__, name);
    }
  }
}

[[nodiscard]] Options memory_options(Timestamp now = 0) {
  Options options;
  options.clock = std::make_shared<ManualClock>(now);
  options.active_segment_max_entries = 4;
  options.max_merge_entries = 65536;
  options.merge_window_ns = 1'000'000'000'000LL;
  options.cold_after_ns = 0;
  options.async_reclaim = false;
  return options;
}

void test_segment_bounds_and_merge() {
  auto options = memory_options();
  options.active_segment_max_entries = 4;
  Store store(options);

  for (int i = 0; i < 4; ++i) {
    store.put_at("k" + std::to_string(i), "v" + std::to_string(i), 10 + i * 10,
                 1'000'000);
  }
  auto snapshot = store.snapshot();
  REQUIRE_EQ(snapshot.segments.size(), std::size_t{1});
  const auto& first = snapshot.segments.front();
  REQUIRE_EQ(first.stats.min_timestamp, Timestamp{10});
  REQUIRE_EQ(first.stats.max_timestamp, Timestamp{40});
  REQUIRE_EQ(first.stats.min_seq, Sequence{1});
  REQUIRE_EQ(first.stats.max_seq, Sequence{4});
  REQUIRE_EQ(first.stats.entry_count, std::size_t{4});
  REQUIRE(!snapshot.active.has_value());

  for (int i = 4; i < 6; ++i) {
    store.put_at("k" + std::to_string(i), "v" + std::to_string(i), 10 + i * 10,
                 1'000'000);
  }
  REQUIRE_EQ(store.snapshot().segments.size(), std::size_t{1});
  REQUIRE(store.snapshot().active.has_value());
  REQUIRE_EQ(store.snapshot().active->stats.min_seq, Sequence{5});
  REQUIRE_EQ(store.snapshot().active->stats.max_seq, Sequence{6});
  REQUIRE(store.verify());

  store.flush();
  const auto merged = store.merge_segments(true);
  REQUIRE(merged.changed);
  REQUIRE_EQ(merged.output_segments, std::size_t{1});
  const auto after = store.snapshot();
  REQUIRE_EQ(after.segments.size(), std::size_t{1});
  const auto& output = after.segments.front();
  REQUIRE_EQ(output.stats.min_timestamp, Timestamp{10});
  REQUIRE_EQ(output.stats.max_timestamp, Timestamp{60});
  REQUIRE_EQ(output.stats.min_seq, Sequence{1});
  REQUIRE_EQ(output.stats.max_seq, Sequence{6});
  REQUIRE_EQ(output.stats.entry_count, std::size_t{6});
  REQUIRE(store.verify());
  for (int i = 0; i < 6; ++i) {
    const auto value = store.get_at("k" + std::to_string(i), 0);
    REQUIRE(value.has_value());
    REQUIRE_EQ(value->value, "v" + std::to_string(i));
  }
}

void test_expired_newer_version_does_not_resurrect_older() {
  auto options = memory_options(0);
  options.active_segment_max_entries = 1;
  Store store(options);

  store.put_at("k", "old", 0, 1'000);
  store.put_at("k", "expired-newer", 10, 30);
  REQUIRE(store.verify());
  REQUIRE_EQ(store.snapshot().segments.size(), std::size_t{2});

  const auto purged = store.purge_expired(50);
  REQUIRE(purged.changed);
  REQUIRE_EQ(purged.removed_segments, std::size_t{1});
  REQUIRE_EQ(purged.removed_entries, std::size_t{1});
  REQUIRE(store.get_at("k", 50) == std::nullopt);
  REQUIRE(store.verify());

  // The tombstone must survive until the older live version is really gone.
  store.put_at("k", "renewed", 60, 5'000);
  const auto renewed = store.get_at("k", 60);
  REQUIRE(renewed.has_value());
  REQUIRE_EQ(renewed->value, "renewed");
  REQUIRE_EQ(renewed->seq, Sequence{3});

  // A newer live version makes both expired tombstones safe to prune.
  const auto second = store.purge_expired(2'000);
  REQUIRE(second.changed);
  REQUIRE_EQ(second.removed_segments, std::size_t{1});
  REQUIRE(second.pruned_tombstones >= 2);
  REQUIRE(store.verify());
  REQUIRE(store.get_at("k", 2'000).has_value());
}

void test_merge_keeps_newer_active_write() {
  auto options = memory_options();
  options.active_segment_max_entries = 2;
  Store store(options);

  store.put_at("k", "old", 0, 1'000);
  store.put_at("x", "x1", 0, 1'000);
  store.put_at("y", "y1", 0, 1'000);
  store.put_at("z", "z1", 0, 1'000);
  REQUIRE_EQ(store.snapshot().segments.size(), std::size_t{2});

  store.put_at("k", "new", 1, 10'000);
  const auto report = store.merge_segments(true);
  REQUIRE(report.changed);
  REQUIRE(store.get_at("k", 1)->value == "new");
  REQUIRE(store.verify());
}

void test_scan_across_hot_cold_migration() {
  auto options = memory_options(100);
  options.active_segment_max_entries = 3;
  options.cold_after_ns = 0;
  Store store(options);

  for (int round = 0; round < 3; ++round) {
    for (int i = 0; i < 5; ++i) {
      store.put_at("key" + std::to_string(i), "v" + std::to_string(round), 100,
                   1'000'000);
    }
  }
  store.flush();

  std::atomic<bool> stop{false};
  std::atomic<std::size_t> scan_errors{0};
  std::thread scanner([&] {
    while (!stop.load(std::memory_order_acquire)) {
      ScanOptions scan_options;
      scan_options.lower_key = "key0";
      scan_options.upper_key = "key9";
      const auto values = store.scan_at(scan_options, 100);
      if (values.size() != 5) {
        scan_errors.fetch_add(1);
      }
      for (std::size_t i = 1; i < values.size(); ++i) {
        if (values[i - 1].key >= values[i].key) {
          scan_errors.fetch_add(1);
        }
      }
    }
  });

  for (int i = 0; i < 100; ++i) {
    store.migrate_cold(100);
    store.merge_segments(true);
  }
  stop.store(true, std::memory_order_release);
  scanner.join();
  REQUIRE_EQ(scan_errors.load(), std::size_t{0});
  REQUIRE(store.verify());
  const auto snapshot = store.snapshot();
  REQUIRE(snapshot.segments.size() >= 1);
  for (const auto& info : snapshot.segments) {
    REQUIRE(info.segment_class == SegmentClass::Cold);
  }
  for (int i = 0; i < 5; ++i) {
    REQUIRE(store.get_at("key" + std::to_string(i), 100)->value == "v2");
  }
}

void test_concurrent_mixed_workload() {
  auto clock = std::make_shared<ManualClock>(1'000);
  Options options;
  options.clock = clock;
  options.active_segment_max_entries = 128;
  options.max_merge_entries = 8192;
  options.merge_window_ns = 1'000'000'000'000LL;
  options.cold_after_ns = 0;
  options.async_reclaim = true;
  Store store(options);

  constexpr int kThreads = 4;
  constexpr int kKeysPerThread = 500;
  constexpr int kRounds = 3;
  std::vector<std::thread> writers;
  std::vector<std::vector<std::string>> expected(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    writers.emplace_back([&, t] {
      for (int round = 0; round < kRounds; ++round) {
        for (int i = 0; i < kKeysPerThread; ++i) {
          const std::string key = "w" + std::to_string(t) + "-" + std::to_string(i);
          const std::string value = "r" + std::to_string(round);
          store.put_until(key, value, 1'000 + 1'000'000'000LL);
        }
      }
    });
  }

  std::atomic<bool> stop{false};
  std::atomic<std::size_t> read_errors{0};
  std::vector<std::thread> readers;
  for (int r = 0; r < 3; ++r) {
    readers.emplace_back([&, r] {
      std::mt19937_64 rng(static_cast<std::uint64_t>(r + 1));
      while (!stop.load(std::memory_order_acquire)) {
        const int t = static_cast<int>(rng() % kThreads);
        const int i = static_cast<int>(rng() % kKeysPerThread);
        const auto entry = store.get_at("w" + std::to_string(t) + "-" +
                                            std::to_string(i), 1'000);
        if (entry.has_value()) {
          if (entry->expire_at <= 1'000 || entry->key.empty()) {
            read_errors.fetch_add(1);
          }
        }
        ScanOptions scan_options;
        scan_options.lower_key = "w0-0";
        scan_options.upper_key = "w4-0";
        scan_options.limit = 64;
        const auto page = store.scan_at(scan_options, 1'000);
        for (std::size_t j = 1; j < page.size(); ++j) {
          if (page[j - 1].key >= page[j].key) {
            read_errors.fetch_add(1);
          }
        }
      }
    });
  }

  std::thread maintenance([&] {
    for (int i = 0; i < 300; ++i) {
      store.maintain(1'000);
      std::this_thread::yield();
    }
  });

  for (auto& thread : writers) {
    thread.join();
  }
  maintenance.join();
  stop.store(true, std::memory_order_release);
  for (auto& thread : readers) {
    thread.join();
  }

  for (int i = 0; i < 5; ++i) {
    store.merge_segments(true);
  }
  REQUIRE_EQ(read_errors.load(), std::size_t{0});
  REQUIRE(store.verify());
  for (int t = 0; t < kThreads; ++t) {
    for (int i = 0; i < kKeysPerThread; ++i) {
      const std::string key = "w" + std::to_string(t) + "-" + std::to_string(i);
      const auto entry = store.get_at(key, 1'000);
      REQUIRE(entry.has_value());
      REQUIRE_EQ(entry->value, "r" + std::to_string(kRounds - 1));
    }
  }
}

void test_concurrent_renewal_against_eviction() {
  auto clock = std::make_shared<ManualClock>(200);
  Options options;
  options.clock = clock;
  options.active_segment_max_entries = 32;
  options.max_merge_entries = 4096;
  options.merge_window_ns = 1'000'000'000'000LL;
  options.cold_after_ns = 0;
  options.async_reclaim = true;
  Store store(options);

  constexpr int kThreads = 4;
  constexpr int kKeys = 200;
  constexpr int kRounds = 8;
  std::vector<std::thread> writers;
  for (int t = 0; t < kThreads; ++t) {
    writers.emplace_back([&, t] {
      for (int i = 0; i < kKeys; ++i) {
        const std::string key = "r" + std::to_string(t) + "-" + std::to_string(i);
        // An immediately expired version is written first. If it is dropped,
        // its tombstone must not reveal any older version.
        store.put_until(key, "dead", 150);
        for (int round = 0; round < kRounds; ++round) {
          store.put_until(key, "live" + std::to_string(round), 1'000'000);
        }
      }
    });
  }

  std::atomic<bool> stop{false};
  std::thread maintainer([&] {
    while (!stop.load(std::memory_order_acquire)) {
      store.maintain(200);
      std::this_thread::yield();
    }
  });
  std::thread purger([&] {
    while (!stop.load(std::memory_order_acquire)) {
      store.purge_expired(200);
      std::this_thread::yield();
    }
  });

  for (auto& thread : writers) {
    thread.join();
  }
  stop.store(true, std::memory_order_release);
  maintainer.join();
  purger.join();

  for (int i = 0; i < 3; ++i) {
    store.maintain(200);
    store.merge_segments(true);
  }
  REQUIRE(store.verify());
  for (int t = 0; t < kThreads; ++t) {
    for (int i = 0; i < kKeys; ++i) {
      const std::string key = "r" + std::to_string(t) + "-" + std::to_string(i);
      const auto entry = store.get_at(key, 200);
      REQUIRE(entry.has_value());
      REQUIRE_EQ(entry->value, "live" + std::to_string(kRounds - 1));
    }
  }
}

void test_persistence_roundtrip_and_orphan_cleanup() {
  TempDir temp("roundtrip");
  Options options;
  options.clock = std::make_shared<ManualClock>(0);
  options.active_segment_max_entries = 4;
  options.directory = temp.path();
  options.sync_writes = true;
  options.async_reclaim = false;

  {
    Store store(options);
    for (int i = 0; i < 20; ++i) {
      store.put_until("key" + std::to_string(i), "value" + std::to_string(i), 1'000'000);
    }
    store.flush();
    REQUIRE(store.verify());
  }

  // Simulate crash residue: an unreferenced final artifact and a temp file.
  {
    std::ofstream orphan(temp.path() / "seg-99999.dat", std::ios::binary);
    orphan << "garbage";
    std::ofstream temporary(temp.path() / "seg-100000.tmp", std::ios::binary);
    temporary << "partial";
  }

  {
    Store store(options);
    for (int i = 0; i < 20; ++i) {
      const auto entry = store.get_at("key" + std::to_string(i), 0);
      REQUIRE(entry.has_value());
      REQUIRE_EQ(entry->value, "value" + std::to_string(i));
    }
    REQUIRE(store.verify());
    REQUIRE(!fs::exists(temp.path() / "seg-99999.dat"));
    REQUIRE(!fs::exists(temp.path() / "seg-100000.tmp"));
    require_no_temporary_files(temp.path());
    REQUIRE_EQ(count_segment_artifacts(temp.path()),
               store.snapshot().segments.size());
  }

  {
    Store store(options);
    REQUIRE(store.verify());
    require_no_temporary_files(temp.path());
  }
}

[[nodiscard]] int run_child(const fs::path& directory, FailPoint failpoint,
                            bool merge_scenario) {
  const pid_t pid = ::fork();
  if (pid < 0) {
    throw TestFailure("fork failed");
  }
  if (pid == 0) {
    try {
      auto armed = std::make_shared<std::atomic<bool>>(false);
      Options options;
      options.clock = std::make_shared<ManualClock>(0);
      options.active_segment_max_entries = 4;
      options.max_merge_entries = 1024;
      options.merge_window_ns = 1'000'000'000'000LL;
      options.directory = directory;
      options.sync_writes = true;
      options.async_reclaim = false;
      options.failpoint = [armed, failpoint](FailPoint point) {
        if (armed->load(std::memory_order_acquire) && point == failpoint) {
          ::_exit(77);
        }
      };
      Store store(options);
      for (int i = 0; i < 20; ++i) {
        store.put_until("key" + std::to_string(i), "value" + std::to_string(i),
                        1'000'000);
      }
      if (merge_scenario) {
        armed->store(true, std::memory_order_release);
        const auto report = store.merge_segments(true);
        if (report.changed) {
          store.reclaim_now();
        }
      } else {
        store.put_until("extra", "extra-value", 1'000'000);
        armed->store(true, std::memory_order_release);
        store.flush();
      }
      ::_exit(71);
    } catch (const std::exception&) {
      ::_exit(70);
    }
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    throw TestFailure("waitpid failed");
  }
  if (!WIFEXITED(status)) {
    throw TestFailure("child did not exit normally");
  }
  return WEXITSTATUS(status);
}

void verify_crash_survivors(const fs::path& directory, bool include_extra) {
  Options options;
  options.clock = std::make_shared<ManualClock>(0);
  options.active_segment_max_entries = 4;
  options.directory = directory;
  options.sync_writes = true;
  options.async_reclaim = false;
  Store store(options);
  for (int i = 0; i < 20; ++i) {
    const auto entry = store.get_at("key" + std::to_string(i), 0);
    REQUIRE(entry.has_value());
    REQUIRE_EQ(entry->value, "value" + std::to_string(i));
  }
  if (include_extra) {
    const auto extra = store.get_at("extra", 0);
    REQUIRE(extra.has_value());
    REQUIRE_EQ(extra->value, "extra-value");
  }
  REQUIRE(store.verify());
  require_no_temporary_files(directory);
  REQUIRE_EQ(count_segment_artifacts(directory), store.snapshot().segments.size());
}

void test_crash_injection_merge_and_checkpoint() {
  const FailPoint merge_points[] = {
      FailPoint::SegmentTempWritten,
      FailPoint::SegmentRenamed,
      FailPoint::BeforeManifestCommit,
      FailPoint::AfterManifestCommit,
      FailPoint::BeforeArtifactRemoval,
  };
  for (const auto point : merge_points) {
    TempDir temp("crash-merge-" + std::to_string(static_cast<int>(point)));
    const auto code = run_child(temp.path(), point, true);
    REQUIRE_EQ(code, 77);
    verify_crash_survivors(temp.path(), false);
  }

  const FailPoint checkpoint_points[] = {
      FailPoint::BeforeWalCheckpoint,
      FailPoint::AfterWalCheckpoint,
  };
  for (const auto point : checkpoint_points) {
    TempDir temp("crash-checkpoint-" + std::to_string(static_cast<int>(point)));
    const auto code = run_child(temp.path(), point, false);
    REQUIRE_EQ(code, 77);
    verify_crash_survivors(temp.path(), true);
  }
}

[[nodiscard]] int run_purge_crash_child(const fs::path& directory, FailPoint point) {
  const pid_t pid = ::fork();
  if (pid < 0) {
    throw TestFailure("fork failed");
  }
  if (pid == 0) {
    try {
      auto armed = std::make_shared<std::atomic<bool>>(false);
      Options options;
      options.clock = std::make_shared<ManualClock>(0);
      options.active_segment_max_entries = 1;
      options.directory = directory;
      options.sync_writes = true;
      options.async_reclaim = false;
      options.failpoint = [armed, point](FailPoint p) {
        if (armed->load(std::memory_order_acquire) && p == point) {
          ::_exit(77);
        }
      };
      Store store(options);
      store.put_at("k", "old", 0, 40);
      store.put_at("k", "expired-newer", 10, 30);
      armed->store(true, std::memory_order_release);
      store.purge_expired(50);
      store.reclaim_now();
      ::_exit(71);
    } catch (const std::exception&) {
      ::_exit(70);
    }
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    throw TestFailure("waitpid failed");
  }
  if (!WIFEXITED(status)) {
    throw TestFailure("child did not exit normally");
  }
  return WEXITSTATUS(status);
}

void test_crash_during_eviction() {
  for (const auto point : {FailPoint::BeforeManifestCommit, FailPoint::AfterManifestCommit,
                           FailPoint::BeforeArtifactRemoval}) {
    TempDir temp("crash-purge-" + std::to_string(static_cast<int>(point)));
    const auto code = run_purge_crash_child(temp.path(), point);
    REQUIRE_EQ(code, 77);

    Options options;
    options.clock = std::make_shared<ManualClock>(50);
    options.active_segment_max_entries = 1;
    options.directory = temp.path();
    options.sync_writes = true;
    options.async_reclaim = false;
    Store store(options);
    REQUIRE(store.get_at("k", 50) == std::nullopt);
    REQUIRE(store.verify());
    require_no_temporary_files(temp.path());
    REQUIRE_EQ(count_segment_artifacts(temp.path()), store.snapshot().segments.size());
  }
}

void test_wal_replay_and_persistent_tombstones() {
  TempDir temp("wal-tombstone");
  Options options;
  options.clock = std::make_shared<ManualClock>(0);
  options.active_segment_max_entries = 4;
  options.directory = temp.path();
  options.sync_writes = true;
  options.async_reclaim = false;

  {
    Store store(options);
    store.put_at("wal-key", "wal-value", 0, 1'000'000);
    // Deliberately no flush: recovery must rebuild this from the WAL.
  }
  {
    Store store(options);
    const auto entry = store.get_at("wal-key", 0);
    REQUIRE(entry.has_value());
    REQUIRE_EQ(entry->value, "wal-value");
  }
  {
    Options tomb_options = options;
    tomb_options.active_segment_max_entries = 1;
    Store store(tomb_options);
    store.put_at("k", "old", 10, 1'000);
    store.put_at("k", "expired-newer", 20, 30);
    REQUIRE(store.purge_expired(50).changed);
    REQUIRE(store.get_at("k", 50) == std::nullopt);
    // The tombstone must survive a clean close/reopen as well.
  }
  {
    Store store(options);
    REQUIRE(store.get_at("k", 50) == std::nullopt);
    store.put_at("k", "renewed", 60, 10'000);
    REQUIRE_EQ(store.get_at("k", 60)->value, "renewed");
    REQUIRE(store.verify());
    REQUIRE_EQ(count_segment_artifacts(temp.path()), store.snapshot().segments.size());
  }
}

[[nodiscard]] int run_crash_with_renewal_child(const fs::path& directory) {
  const pid_t pid = ::fork();
  if (pid < 0) {
    throw TestFailure("fork failed");
  }
  if (pid == 0) {
    try {
      auto armed = std::make_shared<std::atomic<bool>>(false);
      Options options;
      options.clock = std::make_shared<ManualClock>(0);
      options.active_segment_max_entries = 64;
      options.max_merge_entries = 4096;
      options.merge_window_ns = 1'000'000'000'000LL;
      options.directory = directory;
      options.sync_writes = true;
      options.async_reclaim = false;
      options.failpoint = [armed](FailPoint point) {
        if (armed->load(std::memory_order_acquire) &&
            point == FailPoint::BeforeManifestCommit) {
          ::_exit(77);
        }
      };
      Store store(options);

      constexpr int kStableKeys = 1000;
      for (int i = 0; i < kStableKeys; ++i) {
        store.put_until("stable-" + std::to_string(i), "stable", 1'000'000);
      }

      std::atomic<int> ready{0};
      std::atomic<bool> stop{false};
      std::vector<std::thread> writers;
      for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&, t] {
          ready.fetch_add(1, std::memory_order_release);
          int round = 0;
          while (!stop.load(std::memory_order_acquire)) {
            for (int i = 0; i < 100; ++i) {
              store.put_until("hot-" + std::to_string(t) + "-" + std::to_string(i),
                              "r" + std::to_string(round), 1'000'000);
            }
            ++round;
          }
        });
      }
      while (ready.load(std::memory_order_acquire) != 4) {
        std::this_thread::yield();
      }
      // Give the writers a chance to overlap with the maintenance operation.
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      armed->store(true, std::memory_order_release);
      for (int attempt = 0; attempt < 1000; ++attempt) {
        store.merge_segments(true);
      }
      stop.store(true, std::memory_order_release);
      for (auto& thread : writers) {
        thread.join();
      }
      ::_exit(71);
    } catch (const std::exception&) {
      ::_exit(70);
    }
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    throw TestFailure("waitpid failed");
  }
  if (!WIFEXITED(status)) {
    throw TestFailure("child did not exit normally");
  }
  return WEXITSTATUS(status);
}

void test_crash_with_concurrent_renewals() {
  TempDir temp("crash-renewal");
  const auto code = run_crash_with_renewal_child(temp.path());
  REQUIRE_EQ(code, 77);

  Options options;
  options.clock = std::make_shared<ManualClock>(0);
  options.active_segment_max_entries = 64;
  options.directory = temp.path();
  options.sync_writes = true;
  options.async_reclaim = false;
  Store store(options);
  for (int i = 0; i < 1000; ++i) {
    const auto entry = store.get_at("stable-" + std::to_string(i), 0);
    REQUIRE(entry.has_value());
    REQUIRE_EQ(entry->value, "stable");
  }
  for (int t = 0; t < 4; ++t) {
    for (int i = 0; i < 100; ++i) {
      const auto entry = store.get_at("hot-" + std::to_string(t) + "-" +
                                          std::to_string(i), 0);
      if (entry.has_value()) {
        REQUIRE(entry->value.starts_with("r"));
      }
    }
  }
  REQUIRE(store.verify());
  require_no_temporary_files(temp.path());
  REQUIRE_EQ(count_segment_artifacts(temp.path()), store.snapshot().segments.size());
}

void test_verify_detects_and_maintains_exact_ranges() {
  auto options = memory_options(0);
  options.active_segment_max_entries = 2;
  Store store(options);
  for (int i = 0; i < 100; ++i) {
    store.put_at("k" + std::to_string(i), "v", i, 10'000 + i);
  }
  REQUIRE(store.verify());
  for (int i = 0; i < 10; ++i) {
    store.merge_segments(false);
    store.migrate_cold(1'000'000);
    store.purge_expired(0);
  }
  REQUIRE(store.verify());
  std::size_t total = 0;
  for (const auto& info : store.snapshot().segments) {
    total += info.stats.entry_count;
    REQUIRE(info.stats.min_timestamp <= info.stats.max_timestamp);
    REQUIRE(info.stats.min_seq <= info.stats.max_seq);
  }
  REQUIRE_EQ(total, std::size_t{100});
}

}  // namespace

int main() {
  const std::pair<const char*, std::function<void()>> tests[] = {
      {"segment bounds and merge", test_segment_bounds_and_merge},
      {"expired newer version does not resurrect older",
       test_expired_newer_version_does_not_resurrect_older},
      {"merge keeps newer active write", test_merge_keeps_newer_active_write},
      {"scan across hot/cold migration", test_scan_across_hot_cold_migration},
      {"concurrent mixed workload", test_concurrent_mixed_workload},
      {"concurrent renewal against eviction",
       test_concurrent_renewal_against_eviction},
      {"persistence roundtrip and orphan cleanup",
       test_persistence_roundtrip_and_orphan_cleanup},
      {"crash injection merge and checkpoint", test_crash_injection_merge_and_checkpoint},
      {"crash during eviction", test_crash_during_eviction},
      {"WAL replay and persistent tombstones",
       test_wal_replay_and_persistent_tombstones},
      {"crash with concurrent renewals", test_crash_with_concurrent_renewals},
      {"exact ranges after maintenance", test_verify_detects_and_maintains_exact_ranges},
  };

  std::size_t failures = 0;
  for (const auto& [name, test] : tests) {
    try {
      test();
      std::cout << "PASS " << name << '\n';
    } catch (const std::exception& error) {
      ++failures;
      std::cerr << "FAIL " << name << ": " << error.what() << '\n';
    }
  }

  if (failures != 0) {
    std::cerr << failures << " test(s) failed\n";
    return 1;
  }
  std::cout << "All tests passed\n";
  return 0;
}
