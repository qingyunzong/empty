#include "ps_column_store/column_store.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <thread>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;
using namespace ps_column_store;

namespace {

int g_failures = 0;
std::atomic<uint64_t> g_temp_counter{0};

#define EXPECT(condition)                                                        \
  do {                                                                           \
    if (!(condition)) {                                                          \
      ++g_failures;                                                             \
      std::cerr << "EXPECT failed: " << #condition << " at " << __FILE__ << ":" \
                << __LINE__ << '\n';                                             \
    }                                                                            \
  } while (0)

#define EXPECT_EQ(actual, expected)                                             \
  do {                                                                           \
    auto actual_value = (actual);                                                 \
    auto expected_value = (expected);                                           \
    if (!(actual_value == expected_value)) {                                     \
      ++g_failures;                                                             \
      std::cerr << "EXPECT_EQ failed: " << #actual << "=" << actual_value       \
                << " expected " << #expected << "=" << expected_value << " at "  \
                << __FILE__ << ":" << __LINE__ << '\n';                         \
    }                                                                            \
  } while (0)

fs::path test_root() {
  if (const char* env = std::getenv("PS_COLUMN_STORE_TEST_DIR"); env && *env)
    return fs::path(env);
  if (const char* tmp = std::getenv("TMPDIR"); tmp && *tmp)
    return fs::path(tmp) / "ps-column-store-tests";
  return fs::current_path() / "ps-test-runtime";
}

struct TempDirectory {
  fs::path path;
  explicit TempDirectory(const std::string& label) {
    path = test_root() /
           (label + "-" + std::to_string(::getpid()) + "-" +
            std::to_string(g_temp_counter.fetch_add(1)));
    fs::create_directories(path);
  }
  ~TempDirectory() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

void append_sequential_rows(Store& store, int64_t begin, uint32_t count) {
  std::vector<int64_t> id(count);
  std::vector<int64_t> score(count);
  std::vector<double> ratio(count);
  std::vector<std::string> label(count);
  for (uint32_t i = 0; i < count; ++i) {
    const int64_t global = begin + static_cast<int64_t>(i);
    id[i] = global;
    score[i] = (global * 37) % 1000;
    ratio[i] = static_cast<double>(global) * 0.25;
    label[i] = "row-" + std::to_string(global);
  }
  BatchBuilder builder;
  builder.add_int64("id", id)
      .add_int64("score", score)
      .add_float64("ratio", ratio)
      .add_string("label", label);
  (void)store.append(std::move(builder).build());
}

uint64_t expected_score_range(int64_t begin, int64_t count, int64_t low,
                             int64_t high) {
  uint64_t result = 0;
  for (int64_t i = 0; i < count; ++i) {
    const int64_t score = ((begin + i) * 37) % 1000;
    if (score >= low && score <= high) ++result;
  }
  return result;
}

void check_basic_query_results(const QueryResult& result,
                               int64_t begin, int64_t count,
                               const std::vector<Predicate>& predicates) {
  (void)predicates;
  for (std::size_t i = 0; i < result.row_ids.size(); ++i) {
    const int64_t global = static_cast<int64_t>(result.row_ids[i]);
    EXPECT(global >= begin && global < begin + count);
    EXPECT_EQ(result.columns[0].int64_values[i], global);
    EXPECT_EQ(result.columns[1].int64_values[i], (global * 37) % 1000);
    EXPECT(std::abs(result.columns[2].float64_values[i] -
                    static_cast<double>(global) * 0.25) < 1e-9);
    EXPECT_EQ(result.columns[3].string_values[i], "row-" + std::to_string(global));
  }
}

void test_basic_persistence_and_archive() {
  TempDirectory directory("basic");
  const Predicate score_range = Predicate::between("score", 100LL, 200LL);
  const uint64_t expected_score = expected_score_range(0, 2000, 100, 200);

  {
    Store store(directory.path);
    append_sequential_rows(store, 0, 1000);
    append_sequential_rows(store, 1000, 1000);
    EXPECT_EQ(store.stats().total_rows, 2000U);
    EXPECT_EQ(store.count({score_range}), expected_score);

    QueryResult result = store.query({score_range});
    EXPECT_EQ(result.matched_rows, expected_score);
    EXPECT_EQ(result.row_ids.size(), expected_score);
    EXPECT_EQ(result.columns.size(), 4U);
    check_basic_query_results(result, 0, 2000, {score_range});

    const std::vector<Predicate> multi = {
        Predicate::between("id", 500LL, 1500LL),
        score_range,
        Predicate::greater("ratio", 100.0)};
    uint64_t expected_multi = 0;
    for (int64_t global = 0; global < 2000; ++global) {
      const int64_t score = (global * 37) % 1000;
      if (global >= 500 && global <= 1500 && score >= 100 && score <= 200 &&
          static_cast<double>(global) * 0.25 > 100.0) {
        ++expected_multi;
      }
    }
    QueryResult multi_result = store.query(multi);
    EXPECT_EQ(multi_result.matched_rows, expected_multi);

    EXPECT_EQ(store.count({Predicate::equal("label", std::string("row-1234"))}),
              1U);
    QueryResult label_result =
        store.query({Predicate::equal("label", std::string("row-1234"))});
    EXPECT_EQ(label_result.row_ids[0], 1234U);

    QueryOptions limited_options;
    limited_options.limit = 10;
    QueryResult limited = store.query({score_range}, limited_options);
    EXPECT_EQ(limited.row_ids.size(), 10U);
    EXPECT(limited.truncated);

    store.archive();
    StoreStats archived_stats = store.stats();
    EXPECT(archived_stats.archive_segments >= 1);
    EXPECT_EQ(archived_stats.pending_wal_batches, 0U);
    EXPECT_EQ(store.count({score_range}), expected_score);
    QueryResult archived_result = store.query({score_range});
    EXPECT_EQ(archived_result.matched_rows, expected_score);
    check_basic_query_results(archived_result, 0, 2000, {score_range});
  }

  {
    Store reopened(directory.path);
    EXPECT_EQ(reopened.stats().total_rows, 2000U);
    EXPECT_EQ(reopened.count({score_range}), expected_score);
    const std::vector<Predicate> multi = {
        Predicate::between("id", 500LL, 1500LL),
        score_range,
        Predicate::greater("ratio", 100.0)};
    EXPECT(reopened.count(multi) > 0);
    QueryResult reopened_result = reopened.query({score_range});
    EXPECT_EQ(reopened_result.row_ids.size(), expected_score);
    check_basic_query_results(reopened_result, 0, 2000, {score_range});
    reopened.archive();
  }
}

void test_compression_reduces_disk() {
  TempDirectory directory("compress");
  constexpr uint32_t rows = 100000;
  StoreOptions options;
  options.archive_wal_bytes = 1;
  options.archive_min_batches = 1;
  {
    Store store(directory.path, options);

    std::vector<int64_t> sequence(rows);
    std::vector<std::string> category(rows);
    const char* categories[] = {"alpha", "beta", "gamma", "delta"};
    for (uint32_t i = 0; i < rows; ++i) {
      sequence[i] = static_cast<int64_t>(i);
      category[i] = categories[i % 4];
    }
    BatchBuilder builder;
    builder.add_int64("sequence", sequence).add_string("category", category);
    (void)store.append(std::move(builder).build());

    const uint64_t logical_bytes = store.stats().logical_uncompressed_bytes;
    store.archive();
    const StoreStats stats = store.stats();
    std::cerr << "compression disk=" << stats.disk_bytes
              << " logical=" << logical_bytes << '\n';
    EXPECT(logical_bytes > 1000000U);
    EXPECT(stats.disk_bytes < logical_bytes / 2);
    EXPECT_EQ(store.count({Predicate::between("sequence", 1000LL, 2000LL)}),
              1001U);
  }

  Store reopened(directory.path);
  EXPECT_EQ(reopened.count({Predicate::between("sequence", 1000LL, 2000LL)}),
            1001U);
  QueryOptions row_id_options;
  row_id_options.return_values = false;
  row_id_options.return_row_ids = true;
  QueryResult result = reopened.query(
      {Predicate::equal("category", std::string("gamma"))}, row_id_options);
  EXPECT_EQ(result.matched_rows, rows / 4);
  EXPECT_EQ(result.row_ids.size(), rows / 4);
}

void test_concurrent_batch_alignment() {
  TempDirectory directory("concurrent");
  constexpr int writers = 8;
  constexpr int batches_per_writer = 24;
  constexpr uint32_t rows_per_batch = 128;
  const uint64_t total =
      static_cast<uint64_t>(writers) * batches_per_writer * rows_per_batch;
  {
  Store store(directory.path);

  std::vector<std::thread> threads;
  for (int writer = 0; writer < writers; ++writer) {
    threads.emplace_back([&, writer] {
      for (int batch = 0; batch < batches_per_writer; ++batch) {
        std::vector<int64_t> writer_column(rows_per_batch);
        std::vector<int64_t> batch_column(rows_per_batch);
        std::vector<int64_t> local_column(rows_per_batch);
        std::vector<int64_t> marker_column(rows_per_batch);
        for (uint32_t row = 0; row < rows_per_batch; ++row) {
          writer_column[row] = writer;
          batch_column[row] = batch;
          local_column[row] = static_cast<int64_t>(row);
          marker_column[row] =
              static_cast<int64_t>(writer) * 1000000 + batch * 1000 + row;
        }
        BatchBuilder builder;
        builder.add_int64("writer", writer_column)
            .add_int64("batch", batch_column)
            .add_int64("local", local_column)
            .add_int64("marker", marker_column);
        (void)store.append(std::move(builder).build());
      }
    });
  }
  for (auto& thread : threads) thread.join();

  EXPECT_EQ(store.stats().total_rows, total);
  QueryResult result = store.query({});
  EXPECT_EQ(result.matched_rows, total);
  EXPECT_EQ(result.row_ids.size(), total);
  std::unordered_set<int64_t> markers;
  markers.reserve(static_cast<std::size_t>(total * 2));
  for (std::size_t i = 0; i < result.row_ids.size(); ++i) {
    const int64_t writer = result.columns[0].int64_values[i];
    const int64_t batch = result.columns[1].int64_values[i];
    const int64_t local = result.columns[2].int64_values[i];
    const int64_t marker = result.columns[3].int64_values[i];
    EXPECT_EQ(marker, writer * 1000000 + batch * 1000 + local);
    EXPECT(markers.insert(marker).second);
    EXPECT(result.row_ids[i] < total);
  }
  EXPECT_EQ(markers.size(), static_cast<std::size_t>(total));

  store.archive();
  QueryResult archived = store.query({});
  EXPECT_EQ(archived.matched_rows, total);
  std::unordered_set<int64_t> archived_markers;
  archived_markers.reserve(static_cast<std::size_t>(total * 2));
  for (std::size_t i = 0; i < archived.row_ids.size(); ++i) {
    const int64_t marker = archived.columns[3].int64_values[i];
    EXPECT(archived_markers.insert(marker).second);
  }
  EXPECT_EQ(archived_markers.size(), static_cast<std::size_t>(total));
  }

  Store reopened(directory.path);
  QueryResult reopened_result = reopened.query({});
  EXPECT_EQ(reopened_result.matched_rows, total);
  std::unordered_set<int64_t> reopened_markers;
  for (std::size_t i = 0; i < reopened_result.row_ids.size(); ++i) {
    EXPECT(reopened_markers.insert(reopened_result.columns[3].int64_values[i])
               .second);
  }
  EXPECT_EQ(reopened_markers.size(), static_cast<std::size_t>(total));
}

void test_corrupt_tail_truncation() {
  TempDirectory directory("corrupt");
  const fs::path wal_path = directory.path / "wal-000001.wal";

  {
    Store store(directory.path);
    for (int batch = 0; batch < 5; ++batch)
      append_sequential_rows(store, batch * 1000, 1000);
    EXPECT_EQ(store.stats().total_rows, 5000U);
  }
  EXPECT(fs::exists(wal_path));

  {
    std::ofstream output(wal_path, std::ios::binary | std::ios::app);
    std::vector<char> garbage(128);
    for (std::size_t i = 0; i < garbage.size(); ++i)
      garbage[i] = static_cast<char>(i * 31 + 7);
    output.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
  }

  {
    Store store(directory.path);
    EXPECT_EQ(store.stats().total_rows, 5000U);
    append_sequential_rows(store, 5000, 100);
    EXPECT_EQ(store.stats().total_rows, 5100U);
  }

  {
    FILE* file = std::fopen(wal_path.c_str(), "r+b");
    EXPECT(file != nullptr);
    if (file) {
      std::fseek(file, -1, SEEK_END);
      const int byte = std::fgetc(file);
      std::fseek(file, -1, SEEK_CUR);
      std::fputc(byte ^ 0xFF, file);
      std::fclose(file);
    }
  }

  {
    Store store(directory.path);
    EXPECT_EQ(store.stats().total_rows, 5000U);
    EXPECT_EQ(store.count({Predicate::between("id", 5000LL, 5099LL)}), 0U);
    append_sequential_rows(store, 5000, 100);
    EXPECT_EQ(store.stats().total_rows, 5100U);
    QueryResult result =
        store.query({Predicate::between("id", 0LL, 999LL)});
    EXPECT_EQ(result.matched_rows, 1000U);
  }
}

void test_background_archive_with_readers() {
  TempDirectory directory("background");
  StoreOptions background_options;
  background_options.archive_wal_bytes = 1;
  background_options.archive_min_batches = 1;
  background_options.background_archive_interval =
      std::chrono::milliseconds(20);
  background_options.start_background_archive = true;
  auto store = std::make_unique<Store>(directory.path, background_options);
  append_sequential_rows(*store, 0, 1000);

  std::atomic<bool> stop_readers{false};
  std::atomic<uint64_t> read_errors{0};
  std::vector<std::thread> readers;
  for (int reader = 0; reader < 4; ++reader) {
    readers.emplace_back([&] {
      const Predicate fixed_prefix = Predicate::between("id", 0LL, 999LL);
      while (!stop_readers.load()) {
        if (store->count({fixed_prefix}) != 1000U)
          read_errors.fetch_add(1);
      }
    });
  }

  for (int batch = 1; batch <= 20; ++batch)
    append_sequential_rows(*store, batch * 1000, 1000);
  std::this_thread::sleep_for(std::chrono::milliseconds(250));
  stop_readers.store(true);
  for (auto& reader : readers) reader.join();
  store->stop_background_archive();

  EXPECT_EQ(read_errors.load(), 0U);
  EXPECT_EQ(store->stats().total_rows, 21000U);
  EXPECT_EQ(store->count({Predicate::between("id", 0LL, 999LL)}), 1000U);
  store.reset();

  Store reopened(directory.path);
  EXPECT_EQ(reopened.stats().total_rows, 21000U);
  EXPECT_EQ(reopened.count({Predicate::between("id", 0LL, 999LL)}), 1000U);
}

void run_test(const char* name, void (*test)()) {
  std::cout << "[ RUN      ] " << name << '\n';
  const int before = g_failures;
  try {
    test();
  } catch (const std::exception& error) {
    ++g_failures;
    std::cerr << "FATAL exception in " << name << ": " << error.what() << '\n';
  } catch (...) {
    ++g_failures;
    std::cerr << "FATAL unknown exception in " << name << '\n';
  }
  if (g_failures == before) std::cout << "[       OK ] " << name << '\n';
}

}  // namespace

int main() {
  fs::create_directories(test_root());
  run_test("basic_persistence_and_archive", test_basic_persistence_and_archive);
  run_test("compression_reduces_disk", test_compression_reduces_disk);
  run_test("concurrent_batch_alignment", test_concurrent_batch_alignment);
  run_test("corrupt_tail_truncation", test_corrupt_tail_truncation);
  run_test("background_archive_with_readers",
           test_background_archive_with_readers);
  std::cout << (g_failures == 0 ? "ALL TESTS PASSED\n"
                                : "TESTS FAILED\n");
  return g_failures == 0 ? 0 : 1;
}
