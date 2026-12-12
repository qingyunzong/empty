#include "ps_column_store/column_store.hpp"

#include <atomic>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace ps_column_store;

namespace {

int g_failures = 0;

#define CHECK(condition)                                                         \
  do {                                                                           \
    if (!(condition)) {                                                          \
      ++g_failures;                                                             \
      std::cerr << "crash test CHECK failed: " << #condition << " at "          \
                << __FILE__ << ':' << __LINE__ << '\n';                         \
    }                                                                            \
  } while (0)

fs::path test_directory() {
  const char* base = std::getenv("TMPDIR");
  fs::path root = base && *base ? fs::path(base) / "ps-crash-tests"
                                : fs::current_path() / "ps-crash-runtime";
  fs::create_directories(root);
  return root / ("crash-" + std::to_string(static_cast<long long>(::getpid())));
}

void run_writer_child(const fs::path& directory) {
  Store store(directory.string());
  constexpr int writers = 4;
  constexpr uint32_t rows_per_batch = 256;
  std::vector<std::thread> threads;

  for (int writer = 0; writer < writers; ++writer) {
    threads.emplace_back([&, writer] {
      uint64_t batch = 0;
      while (true) {
        std::vector<int64_t> writer_column(rows_per_batch);
        std::vector<int64_t> batch_column(rows_per_batch);
        std::vector<int64_t> local_column(rows_per_batch);
        std::vector<int64_t> marker_column(rows_per_batch);
        for (uint32_t row = 0; row < rows_per_batch; ++row) {
          writer_column[row] = writer;
          batch_column[row] = static_cast<int64_t>(batch);
          local_column[row] = static_cast<int64_t>(row);
          marker_column[row] =
              static_cast<int64_t>(writer) * 1000000 +
              static_cast<int64_t>(batch % 1000) * 1000 + row;
        }
        BatchBuilder builder;
        builder.add_int64("writer", writer_column)
            .add_int64("batch", batch_column)
            .add_int64("local", local_column)
            .add_int64("marker", marker_column);
        (void)store.append(std::move(builder).build());
        ++batch;
        if (batch % 4 == 0) ::usleep(200);
      }
    });
  }
  for (auto& thread : threads) thread.join();
}

bool verify_alignment(const fs::path& directory) {
  Store store(directory.string());
  const StoreStats stats = store.stats();
  QueryResult result = store.query({});
  CHECK(result.matched_rows == stats.total_rows);
  CHECK(result.row_ids.size() == stats.total_rows);
  CHECK(result.columns.size() == 4U);

  for (std::size_t i = 0; i < result.row_ids.size(); ++i) {
    const int64_t writer = result.columns[0].int64_values[i];
    const int64_t batch = result.columns[1].int64_values[i];
    const int64_t local = result.columns[2].int64_values[i];
    const int64_t marker = result.columns[3].int64_values[i];
    CHECK(writer >= 0 && writer < 4);
    CHECK(local >= 0 && local < 256);
    CHECK(marker == writer * 1000000 + (batch % 1000) * 1000 + local);
    CHECK(result.row_ids[i] < stats.total_rows);
  }

  QueryOptions row_id_options;
  row_id_options.return_values = false;
  row_id_options.return_row_ids = true;
  const QueryResult prefix =
      store.query({Predicate::between("local", 0LL, 255LL)}, row_id_options);
  CHECK(prefix.matched_rows == stats.total_rows);
  return g_failures == 0;
}

bool kill_cycle(const fs::path& directory, int cycle) {
  const pid_t child = ::fork();
  if (child < 0) {
    std::cerr << "fork failed: " << std::strerror(errno) << '\n';
    return false;
  }
  if (child == 0) {
    try {
      run_writer_child(directory);
    } catch (const std::exception& error) {
      std::cerr << "child failed: " << error.what() << '\n';
    } catch (...) {
      std::cerr << "child failed with unknown exception\n";
    }
    _exit(2);
  }

  ::usleep(450000 + cycle * 150000);
  if (::kill(child, SIGKILL) != 0)
    std::cerr << "kill failed: " << std::strerror(errno) << '\n';
  int status = 0;
  ::waitpid(child, &status, 0);
  CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

  std::cout << "[ INFO ] kill cycle " << cycle
            << " recovered rows=" << '\n';
  return verify_alignment(directory);
}

}  // namespace

int main() {
  const fs::path directory = test_directory();
  fs::create_directories(directory);

  for (int cycle = 0; cycle < 3; ++cycle) {
    if (!kill_cycle(directory, cycle)) {
      std::cerr << "crash recovery cycle " << cycle << " failed\n";
      return 1;
    }
  }

  std::error_code ec;
  fs::remove_all(directory, ec);
  if (g_failures == 0) {
    std::cout << "CRASH RECOVERY TEST PASSED\n";
    return 0;
  }
  std::cerr << "CRASH RECOVERY TEST FAILED\n";
  return 1;
}
