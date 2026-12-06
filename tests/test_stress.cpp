// Concurrent Titan-style BlobFile GC stress test.
//
// Launches writer threads (interleaved large-value overwrites, deletes and
// small inline writes), snapshot-reading threads, a linearizable verifier,
// a pointer-integrity checker and concurrent GC threads. Throughout the run it
// strictly asserts:
//   1. zero old-value resurrection (linearizable expected-state comparison),
//   2. zero dangling / CRC-invalid BlobIndex pointers,
// and after quiescence + GC convergence asserts space recovery meets target.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "titan/titan_engine.h"
#include "test_util.h"

using namespace titan;

namespace {

struct ExpectedState {
  bool deleted = true;
  std::string value;
  uint64_t version = 0;
};

struct Counters {
  std::atomic<uint64_t> writes{0};
  std::atomic<uint64_t> deletes{0};
  std::atomic<uint64_t> inline_writes{0};
  std::atomic<uint64_t> reads{0};
  std::atomic<uint64_t> not_found{0};
  std::atomic<uint64_t> read_errors{0};
  std::atomic<uint64_t> check_rounds{0};
  std::atomic<uint64_t> zombie_findings{0};
  std::atomic<uint64_t> integrity_rounds{0};
  std::atomic<uint64_t> gc_scanned{0};
  std::atomic<uint64_t> gc_stale{0};
  std::atomic<uint64_t> gc_rewritten{0};
  std::atomic<uint64_t> gc_cas_ok{0};
  std::atomic<uint64_t> gc_cas_conflict{0};
  std::atomic<uint64_t> gc_files_deleted{0};
};

struct StressConfig {
  std::string directory;
  int key_count = 512;
  int writer_threads = 10;
  int reader_threads = 8;
  int gc_threads = 2;
  uint64_t duration_ms = 20000;
  double min_recovery = 0.80;
};

std::string KeyName(int index) {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "key-%04d", index);
  return std::string(buffer);
}

std::string BuildLargeValue(int key_index, uint64_t version, int thread_id,
                            uint64_t target_size) {
  char header[192];
  const int header_length = std::snprintf(
      header, sizeof(header), "TITANV1|key-%04d|v%012llu|t%d|", key_index,
      static_cast<unsigned long long>(version), thread_id);
  std::string value(header, static_cast<std::size_t>(header_length));
  while (value.size() < static_cast<std::size_t>(target_size)) {
    const char filler = static_cast<char>(
        'A' + ((version + value.size() + static_cast<std::size_t>(thread_id)) %
               26U));
    value.push_back(filler);
  }
  value.resize(static_cast<std::size_t>(target_size));
  return value;
}

class FailureReporter {
 public:
  void Report(const std::string& message) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (first_message_.empty()) {
        first_message_ = message;
      }
      ++count_;
    }
    failed_.store(true);
    std::fprintf(stderr, "[STRESS-FAIL] %s\n", message.c_str());
  }

  bool failed() const { return failed_.load(); }
  std::string first_message() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return first_message_;
  }
  std::size_t count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
  }

 private:
  std::atomic<bool> failed_{false};
  mutable std::mutex mutex_;
  std::string first_message_;
  std::size_t count_ = 0;
};

// Linearizable expected-state verification. All mutators hold expected_mutex
// across their engine operation and expected-map update, so while this check
// holds the mutex the engine's latest state must exactly match `expected`.
void VerifyLinearizable(TitanEngine& engine,
                       const std::vector<ExpectedState>& expected,
                       std::mutex& expected_mutex, Counters& counters,
                       FailureReporter& failures) {
  std::lock_guard<std::mutex> lock(expected_mutex);
  for (int i = 0; i < static_cast<int>(expected.size()); ++i) {
    const std::string key = KeyName(i);
    const ExpectedState& state = expected[static_cast<std::size_t>(i)];
    std::string actual;
    Status status = engine.Get(key, &actual);
    if (state.deleted) {
      if (status.ok() || status.code() != StatusCode::NotFound) {
        counters.zombie_findings.fetch_add(1);
        failures.Report("ZOMBIE/RESURRECTION: key " + key +
                        " expected deleted but Get returned status " +
                        status.ToString());
        return;
      }
    } else {
      if (!status.ok()) {
        counters.zombie_findings.fetch_add(1);
        failures.Report("MISSING LIVE VALUE: key " + key + ": " +
                        status.ToString());
        return;
      }
      if (actual != state.value) {
        counters.zombie_findings.fetch_add(1);
        failures.Report("STALE/ZOMBIE VALUE: key " + key + " version " +
                        std::to_string(state.version) +
                        " was not the current value after GC");
        return;
      }
    }
  }
}

void WriterLoop(TitanEngine& engine, const StressConfig& config, int thread_id,
               std::vector<ExpectedState>& expected,
               std::vector<uint64_t>& versions, std::mutex& expected_mutex,
               Counters& counters, FailureReporter& failures,
               std::atomic<bool>& stop,
               std::chrono::steady_clock::time_point deadline) {
  std::mt19937_64 rng(
      UINT64_C(0x5EED000000000000) ^
      static_cast<uint64_t>(thread_id) * UINT64_C(0x9E3779B97F4A7C15));
  while (!stop.load() && !failures.failed() &&
         std::chrono::steady_clock::now() < deadline) {
    const int key_index = static_cast<int>(rng() %
                                           static_cast<uint64_t>(config.key_count));
    const uint64_t op = rng() % 100U;
    const std::string key = KeyName(key_index);

    std::lock_guard<std::mutex> lock(expected_mutex);
    if (op < 68U) {
      const uint64_t version = ++versions[static_cast<std::size_t>(key_index)];
      const uint64_t target_size = 256ULL + (rng() % 900ULL);
      const std::string value =
          BuildLargeValue(key_index, version, thread_id, target_size);
      Status status = engine.Put(key, value);
      if (!status.ok()) {
        failures.Report("Writer Put failed for " + key + ": " +
                        status.ToString());
        return;
      }
      ExpectedState& state = expected[static_cast<std::size_t>(key_index)];
      state.deleted = false;
      state.value = value;
      state.version = version;
      counters.writes.fetch_add(1);
    } else if (op < 88U) {
      Status status = engine.Delete(key);
      if (!status.ok()) {
        failures.Report("Writer Delete failed for " + key + ": " +
                        status.ToString());
        return;
      }
      ExpectedState& state = expected[static_cast<std::size_t>(key_index)];
      state.deleted = true;
      state.value.clear();
      counters.deletes.fetch_add(1);
    } else {
      // Small value: exercises the inline-write path concurrently with GC.
      const uint64_t version = ++versions[static_cast<std::size_t>(key_index)];
      const std::string value =
          "small-" + std::to_string(version) + "-" +
          std::to_string(key_index) + "-padding";
      Status status = engine.Put(key, value);
      if (!status.ok()) {
        failures.Report("Writer inline Put failed for " + key + ": " +
                        status.ToString());
        return;
      }
      ExpectedState& state = expected[static_cast<std::size_t>(key_index)];
      state.deleted = false;
      state.value = value;
      state.version = version;
      counters.inline_writes.fetch_add(1);
    }
  }
}

void ReaderLoop(TitanEngine& engine, const StressConfig& config, int thread_id,
                Counters& counters, FailureReporter& failures,
                std::atomic<bool>& stop) {
  std::mt19937_64 rng(
      UINT64_C(0xBEEF5EED00000000) ^
      static_cast<uint64_t>(thread_id) * UINT64_C(0xBF58476D1CE4E5B9));
  while (!stop.load() && !failures.failed()) {
    const uint64_t snapshot = engine.AcquireSnapshot();
    const int reads = 1 + static_cast<int>(rng() % 4U);
    for (int read_index = 0; read_index < reads; ++read_index) {
      const int key_index = static_cast<int>(
          rng() % static_cast<uint64_t>(config.key_count));
      const std::string key = KeyName(key_index);
      std::string value;
      Status status = engine.Get(key, &value);
      if (status.ok()) {
        counters.reads.fetch_add(1);
        if (value.compare(0, 8, "TITANV1|") == 0) {
          if (value.find(key) == std::string::npos) {
            failures.Report("Reader observed value without its key tag: " +
                            key);
          }
        } else if (value.compare(0, 6, "small-") != 0) {
          failures.Report("Reader observed unexpected value prefix for " + key +
                          ": " + value.substr(0, 32));
        }
      } else if (status.code() == StatusCode::NotFound) {
        counters.not_found.fetch_add(1);
      } else {
        counters.read_errors.fetch_add(1);
        failures.Report("Reader Get failed for " + key + ": " +
                        status.ToString());
      }
      if (failures.failed()) {
        break;
      }
    }
    engine.ReleaseSnapshot(snapshot);
    // Pace read clients: snapshots are short-lived and there are windows in
    // which no snapshot pins GC candidates.
    std::this_thread::sleep_for(
        std::chrono::milliseconds(2 + static_cast<int>(rng() % 8U)));
  }
}

void CheckerLoop(TitanEngine& engine,
                 const std::vector<ExpectedState>& expected,
                 std::mutex& expected_mutex, Counters& counters,
                 FailureReporter& failures, std::atomic<bool>& stop) {
  std::size_t round = 0;
  while (!stop.load() && !failures.failed()) {
    VerifyLinearizable(engine, expected, expected_mutex, counters, failures);
    counters.check_rounds.fetch_add(1);
    if (round % 4U == 0U) {
      std::size_t checked = 0;
      Status status = engine.VerifyAllBlobPointers(&checked);
      counters.integrity_rounds.fetch_add(1);
      if (!status.ok()) {
        failures.Report("Pointer integrity check failed: " + status.ToString());
        return;
      }
    }
    ++round;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

void GcLoop(TitanEngine& engine, Counters& counters,
             FailureReporter& failures, std::atomic<bool>& stop) {
  while (!stop.load() && !failures.failed()) {
    engine.RunCompaction();
    GcRunReport report = engine.RunGcOnce();
    counters.gc_scanned.fetch_add(report.scanned_records);
    counters.gc_stale.fetch_add(report.stale_records);
    counters.gc_rewritten.fetch_add(report.rewritten_records);
    counters.gc_cas_ok.fetch_add(report.cas_succeeded);
    counters.gc_cas_conflict.fetch_add(report.cas_conflicts);
    counters.gc_files_deleted.fetch_add(report.deleted_files.size());
    if (!report.status.ok()) {
      failures.Report("GC run failed: " + report.status.ToString());
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

void AccumulateReport(Counters& counters, const GcRunReport& report) {
  counters.gc_scanned.fetch_add(report.scanned_records);
  counters.gc_stale.fetch_add(report.stale_records);
  counters.gc_rewritten.fetch_add(report.rewritten_records);
  counters.gc_cas_ok.fetch_add(report.cas_succeeded);
  counters.gc_cas_conflict.fetch_add(report.cas_conflicts);
  counters.gc_files_deleted.fetch_add(report.deleted_files.size());
}

StressConfig ParseArgs(int argc, char** argv) {
  StressConfig config;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--quick") {
      config.duration_ms = 6000;
      config.key_count = 320;
      config.writer_threads = 8;
      config.reader_threads = 6;
      config.gc_threads = 2;
    } else if (arg.rfind("--duration-ms=", 0) == 0) {
      config.duration_ms = std::stoull(arg.substr(14));
    } else if (arg.rfind("--keys=", 0) == 0) {
      config.key_count = std::stoi(arg.substr(7));
    } else if (arg.rfind("--writers=", 0) == 0) {
      config.writer_threads = std::stoi(arg.substr(10));
    } else if (arg.rfind("--readers=", 0) == 0) {
      config.reader_threads = std::stoi(arg.substr(10));
    } else if (arg.rfind("--gc-threads=", 0) == 0) {
      config.gc_threads = std::stoi(arg.substr(13));
    } else if (arg.rfind("--min-recovery=", 0) == 0) {
      config.min_recovery = std::stod(arg.substr(16));
    }
  }
  return config;
}

}  // namespace

int main(int argc, char** argv) {
  StressConfig config = ParseArgs(argc, argv);
  const std::string temp_root = titan_test::MakeTempDir("titan-stress");
  if (temp_root.empty()) {
    std::fprintf(stderr, "failed to create temp directory under TMPDIR\n");
    return 2;
  }
  config.directory = temp_root + "/engine";

  TitanOptions options;
  options.blob_directory = config.directory;
  options.blob_threshold = 64;
  options.max_blob_file_size = 128U * 1024U;
  options.block_payload_target = 4096;
  options.sync_blob_files_on_finish = false;
  options.gc.batch.min_discard_ratio = 0.30;
  options.gc.batch.min_gc_batch_size = 0;
  options.gc.batch.max_gc_batch_size = 128ULL * 1024 * 1024;

  TitanEngine engine(options);
  Status open_status = engine.Open();
  if (!open_status.ok()) {
    std::fprintf(stderr, "engine Open failed: %s\n",
                 open_status.ToString().c_str());
    titan_test::RemoveAll(temp_root);
    return 2;
  }

  std::vector<ExpectedState> expected(static_cast<std::size_t>(config.key_count));
  std::vector<uint64_t> versions(static_cast<std::size_t>(config.key_count), 0);
  std::mutex expected_mutex;
  Counters counters;
  FailureReporter failures;
  std::atomic<bool> stop{false};

  // Pre-populate every key with a large separated value, then seal and pin the
  // initial generation with a long-lived snapshot.
  {
    std::lock_guard<std::mutex> lock(expected_mutex);
    for (int i = 0; i < config.key_count; ++i) {
      const std::string key = KeyName(i);
      const std::string value = BuildLargeValue(i, 1, -1, 2048);
      Status status = engine.Put(key, value);
      if (!status.ok()) {
        std::fprintf(stderr, "initial Put failed: %s\n",
                     status.ToString().c_str());
        titan_test::RemoveAll(temp_root);
        return 2;
      }
      expected[static_cast<std::size_t>(i)] = ExpectedState{false, value, 1};
      versions[static_cast<std::size_t>(i)] = 1;
    }
  }
  if (Status flush_status = engine.FlushBlobFiles(); !flush_status.ok()) {
    std::fprintf(stderr, "initial flush failed: %s\n",
                 flush_status.ToString().c_str());
    return 2;
  }
  const uint64_t long_snapshot = engine.AcquireSnapshot();

  const auto deadline =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(config.duration_ms);

  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(config.writer_threads) +
                  static_cast<std::size_t>(config.reader_threads) +
                  static_cast<std::size_t>(config.gc_threads) + 1U);

  for (int t = 0; t < config.writer_threads; ++t) {
    threads.emplace_back(WriterLoop, std::ref(engine), std::cref(config), t,
                         std::ref(expected), std::ref(versions),
                         std::ref(expected_mutex), std::ref(counters),
                         std::ref(failures), std::ref(stop), deadline);
  }
  for (int t = 0; t < config.reader_threads; ++t) {
    threads.emplace_back(ReaderLoop, std::ref(engine), std::cref(config), t,
                         std::ref(counters), std::ref(failures),
                         std::ref(stop));
  }
  for (int t = 0; t < config.gc_threads; ++t) {
    threads.emplace_back(GcLoop, std::ref(engine), std::ref(counters),
                         std::ref(failures), std::ref(stop));
  }
  threads.emplace_back(CheckerLoop, std::ref(engine), std::cref(expected),
                       std::ref(expected_mutex), std::ref(counters),
                       std::ref(failures), std::ref(stop));

  std::this_thread::sleep_for(std::chrono::milliseconds(config.duration_ms));
  stop.store(true);
  for (std::thread& thread : threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }

  engine.ReleaseSnapshot(long_snapshot);

  // Quiesce and converge GC so every reclaimable file is processed and
  // cleaned up now that all snapshots are released.
  engine.FlushBlobFiles();
  GcRunReport convergence = engine.RunGcToConvergence(20000);
  if (!convergence.status.ok()) {
    failures.Report("convergence GC failed: " + convergence.status.ToString());
  }
  AccumulateReport(counters, convergence);
  engine.FlushBlobFiles();
  engine.RunCompaction();
  GcRunReport convergence2 = engine.RunGcToConvergence(20000);
  if (!convergence2.status.ok()) {
    failures.Report("second convergence GC failed: " +
                    convergence2.status.ToString());
  }
  AccumulateReport(counters, convergence2);

  // Final strict checks with no concurrent mutation.
  VerifyLinearizable(engine, expected, expected_mutex, counters, failures);
  std::size_t pointer_count = 0;
  Status pointer_status = engine.VerifyAllBlobPointers(&pointer_count);
  if (!pointer_status.ok()) {
    failures.Report("final pointer verification failed: " +
                    pointer_status.ToString());
  }

  const uint64_t created_bytes = engine.blobs().created_bytes_total();
  const uint64_t reclaimed_bytes = engine.blobs().reclaimed_bytes_total();
  const double recovery_ratio =
      created_bytes == 0
          ? 0.0
          : static_cast<double>(reclaimed_bytes) /
                static_cast<double>(created_bytes);
  const EngineStats stats = engine.GetStats();

  std::printf("\n================ Titan concurrent GC stress ================\n");
  std::printf("duration=%llu ms keys=%d writers=%d readers=%d gc_threads=%d\n",
              static_cast<unsigned long long>(config.duration_ms),
              config.key_count, config.writer_threads, config.reader_threads,
              config.gc_threads);
  std::printf("writes=%llu deletes=%llu inline=%llu reads=%llu "
              "not_found=%llu read_errors=%llu\n",
              static_cast<unsigned long long>(counters.writes.load()),
              static_cast<unsigned long long>(counters.deletes.load()),
              static_cast<unsigned long long>(counters.inline_writes.load()),
              static_cast<unsigned long long>(counters.reads.load()),
              static_cast<unsigned long long>(counters.not_found.load()),
              static_cast<unsigned long long>(counters.read_errors.load()));
  std::printf("check_rounds=%llu integrity_rounds=%llu zombie_findings=%llu\n",
              static_cast<unsigned long long>(counters.check_rounds.load()),
              static_cast<unsigned long long>(counters.integrity_rounds.load()),
              static_cast<unsigned long long>(counters.zombie_findings.load()));
  std::printf("gc scanned=%llu stale=%llu rewritten=%llu cas_ok=%llu "
              "cas_conflict=%llu files_deleted=%llu\n",
              static_cast<unsigned long long>(counters.gc_scanned.load()),
              static_cast<unsigned long long>(counters.gc_stale.load()),
              static_cast<unsigned long long>(counters.gc_rewritten.load()),
              static_cast<unsigned long long>(counters.gc_cas_ok.load()),
              static_cast<unsigned long long>(counters.gc_cas_conflict.load()),
              static_cast<unsigned long long>(counters.gc_files_deleted.load()));
  std::printf("blob created=%llu reclaimed=%llu recovery=%.4f "
              "(target>=%.2f) files_on_disk=%zu pointers_checked=%zu\n",
              static_cast<unsigned long long>(created_bytes),
              static_cast<unsigned long long>(reclaimed_bytes), recovery_ratio,
              config.min_recovery, stats.blob_file_count, pointer_count);
  std::printf("failure_reports=%zu\n", failures.count());
  std::printf("=============================================================\n");

  bool success = !failures.failed() && counters.zombie_findings.load() == 0 &&
                 counters.read_errors.load() == 0 &&
                 counters.gc_cas_ok.load() > 0 &&
                 counters.gc_files_deleted.load() > 0 &&
                 pointer_status.ok() &&
                 recovery_ratio >= config.min_recovery;

  if (success) {
    std::printf("STRESS RESULT: PASS (zero zombies, zero dangling pointers, "
                "recovery %.1f%%)\n",
                recovery_ratio * 100.0);
    titan_test::RemoveAll(temp_root);
    return 0;
  }

  std::fprintf(stderr, "STRESS RESULT: FAIL\n");
  if (!failures.first_message().empty()) {
    std::fprintf(stderr, "first failure: %s\n",
                 failures.first_message().c_str());
  }
  if (recovery_ratio < config.min_recovery) {
    std::fprintf(stderr, "recovery ratio %.4f below target %.2f\n",
                 recovery_ratio, config.min_recovery);
  }
  std::fprintf(stderr, "artifacts retained at: %s\n", temp_root.c_str());
  return 1;
}
