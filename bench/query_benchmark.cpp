#include "ps_column_store/column_store.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;
using namespace ps_column_store;
using Clock = std::chrono::steady_clock;

namespace {

uint64_t parse_u64(int argc, char** argv, const std::string& name,
                  uint64_t fallback) {
  const std::string prefix = "--" + name + "=";
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument.rfind(prefix, 0) == 0)
      return std::stoull(argument.substr(prefix.size()));
    if (argument == "--" + name && i + 1 < argc)
      return std::stoull(argv[i + 1]);
  }
  return fallback;
}

std::string parse_string(int argc, char** argv, const std::string& name,
                         const std::string& fallback) {
  const std::string prefix = "--" + name + "=";
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument.rfind(prefix, 0) == 0)
      return argument.substr(prefix.size());
    if (argument == "--" + name && i + 1 < argc) return argv[i + 1];
  }
  return fallback;
}

double percentile(std::vector<uint64_t> samples, double ratio) {
  std::sort(samples.begin(), samples.end());
  const std::size_t index =
      std::min(samples.size() - 1,
               static_cast<std::size_t>(std::ceil(ratio * samples.size())) - 1);
  return static_cast<double>(samples[index]) / 1'000'000.0;
}

void append_chunk(Store& store, uint64_t begin, uint32_t count) {
  std::vector<int64_t> id(count);
  std::vector<int64_t> bucket(count);
  for (uint32_t i = 0; i < count; ++i) {
    const int64_t global = static_cast<int64_t>(begin + i);
    id[i] = global;
    bucket[i] = static_cast<int64_t>((static_cast<uint64_t>(global) *
                                      2654435761ULL) % 10000ULL);
  }
  BatchBuilder builder;
  builder.add_int64("id", id).add_int64("bucket", bucket);
  (void)store.append(std::move(builder).build());
}

}  // namespace

int main(int argc, char** argv) {
  const uint64_t rows = parse_u64(argc, argv, "rows", 10'000'000);
  const uint32_t batch_rows =
      static_cast<uint32_t>(parse_u64(argc, argv, "batch-rows", 100'000));
  const uint32_t writer_threads =
      static_cast<uint32_t>(parse_u64(argc, argv, "writers", 8));
  const uint32_t queries =
      static_cast<uint32_t>(parse_u64(argc, argv, "queries", 2000));
  const std::string mode = parse_string(argc, argv, "mode", "count");
  const std::string shape = parse_string(argc, argv, "shape", "single");
  const uint64_t sync = parse_u64(argc, argv, "sync", 1);
  const uint32_t warmup =
      static_cast<uint32_t>(parse_u64(argc, argv, "warmup", 200));
  const uint64_t overlap = parse_u64(argc, argv, "overlap", 1);

  const char* tmp = std::getenv("TMPDIR");
  fs::path root = tmp && *tmp ? fs::path(tmp) / "ps-bench"
                              : fs::current_path() / "bench-runtime";
  fs::create_directories(root);
  fs::path directory = root / ("bench-" + std::to_string(rows) + "-" +
                              std::to_string(static_cast<long long>(::getpid())));
  fs::create_directories(directory);

  StoreOptions options;
  options.sync_each_append = sync != 0;
  options.archive_wal_bytes = 1ULL << 20;
  options.archive_min_batches = 1;
  Store store(directory.string(), options);

  const auto write_start = Clock::now();
  const uint32_t batch_count = static_cast<uint32_t>((rows + batch_rows - 1) /
                                                     batch_rows);
  std::atomic<uint32_t> next_batch{0};
  std::vector<std::thread> writers;
  for (uint32_t worker = 0; worker < writer_threads; ++worker) {
    writers.emplace_back([&] {
      while (true) {
        const uint32_t batch = next_batch.fetch_add(1);
        if (batch >= batch_count) break;
        const uint64_t begin = static_cast<uint64_t>(batch) * batch_rows;
        const uint32_t count = static_cast<uint32_t>(
            std::min<uint64_t>(batch_rows, rows - begin));
        append_chunk(store, begin, count);
      }
    });
  }
  for (auto& writer : writers) writer.join();
  const double write_seconds =
      std::chrono::duration<double>(Clock::now() - write_start).count();

  const StoreStats after_write = store.stats();
  std::cout << "rows=" << rows << " batches=" << batch_count
            << " write_seconds=" << std::fixed << std::setprecision(3)
            << write_seconds << " wal_mb="
            << after_write.wal_bytes / (1024.0 * 1024.0)
            << " logical_mb="
            << after_write.logical_uncompressed_bytes / (1024.0 * 1024.0)
            << '\n';

  QueryOptions query_options;
  query_options.return_values = (mode == "values");
  query_options.return_row_ids = (mode != "count");
  if (mode == "ids") query_options.return_values = false;

  auto make_predicates = [&](uint32_t query) {
    const uint64_t target = (static_cast<uint64_t>(query) * 97ULL) % 9900ULL;
    std::vector<Predicate> predicates;
    predicates.push_back(
        Predicate::between("bucket", static_cast<int64_t>(target),
                           static_cast<int64_t>(target + 99)));
    if (shape == "multi") {
      const uint64_t id_width = std::max<uint64_t>(1, rows / 100);
      const uint64_t id_low =
          (static_cast<uint64_t>(query) * 1009ULL) %
          std::max<uint64_t>(1, rows - id_width);
      predicates.push_back(Predicate::between(
          "id", static_cast<int64_t>(id_low),
          static_cast<int64_t>(id_low + id_width - 1)));
    }
    return predicates;
  };

  auto run_query = [&](const std::vector<Predicate>& predicates) -> uint64_t {
    if (mode == "count") return store.count(predicates);
    QueryResult result = store.query(predicates, query_options);
    uint64_t contribution = result.matched_rows;
    if (mode == "values" && !result.columns.empty())
      contribution += result.columns[0].int64_values.size();
    return contribution;
  };

  std::thread archiver;
  if (overlap != 0) {
    archiver = std::thread([&] {
      try {
        store.archive();
      } catch (const std::exception& error) {
        std::cerr << "archive failed: " << error.what() << '\n';
      }
    });
  } else {
    try {
      store.archive();
    } catch (const std::exception& error) {
      std::cerr << "archive failed: " << error.what() << '\n';
      return 1;
    }
  }

  for (uint32_t warm = 0; warm < warmup; ++warm) {
    (void)run_query(make_predicates(warm));
  }

  std::vector<uint64_t> latencies;
  latencies.reserve(queries);
  uint64_t checksum = 0;

  for (uint32_t query = 0; query < queries; ++query) {
    const std::vector<Predicate> predicates = make_predicates(query);
    const auto start = Clock::now();
    checksum += run_query(predicates);
    const auto end = Clock::now();
    latencies.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            end - start)
                            .count());

    if (query == 199 && queries > 199) {
      const StoreStats stats = store.stats();
      std::cout << "mid-query archive_segments=" << stats.archive_segments
                << " pending_batches=" << stats.pending_wal_batches
                << " archive_in_progress=" << stats.archive_in_progress
                << '\n';
    }
  }
  if (archiver.joinable()) archiver.join();

  const StoreStats final_stats = store.stats();
  std::cout << "mode=" << mode << " shape=" << shape
            << " queries=" << queries << " warmup=" << warmup
            << " overlap=" << overlap << " checksum=" << checksum
            << " disk_mb=" << final_stats.disk_bytes / (1024.0 * 1024.0)
            << " archive_mb=" << final_stats.archive_bytes / (1024.0 * 1024.0)
            << " archive_segments=" << final_stats.archive_segments
            << " pending=" << final_stats.pending_wal_batches << '\n';
  std::cout << "latency_ms p50=" << percentile(latencies, 0.50)
            << " p95=" << percentile(latencies, 0.95)
            << " p99=" << percentile(latencies, 0.99)
            << " p999=" << percentile(latencies, 0.999)
            << " max=" << percentile(latencies, 1.0) << '\n';

  fs::remove_all(directory);
  return 0;
}
