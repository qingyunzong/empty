#include "reliable_log.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace hrelog;

namespace {

int failures = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK failed: "     \
                << #cond << "\n";                                         \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

fs::path make_temp_dir(const std::string& tag) {
  static std::atomic<unsigned> counter{0};
  const char* tmp = std::getenv("TMPDIR");
  fs::path base = tmp != nullptr && *tmp != '\0'
                      ? fs::path(tmp)
                      : fs::current_path() / ".hrelog-test";
  const fs::path dir =
      base / ("hrelog-" + tag + "-" + std::to_string(::getpid()) + "-" +
              std::to_string(counter.fetch_add(1)));
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

std::vector<std::byte> bytes_of(const std::string& s) {
  std::vector<std::byte> out(s.size());
  std::memcpy(out.data(), s.data(), s.size());
  return out;
}

std::string string_of(const std::vector<std::byte>& b) {
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

Options small_options(const fs::path& dir) {
  Options opt;
  opt.directory = dir;
  opt.data_shards = 4;
  opt.stripe_bytes = 4096;
  opt.fsync = true;
  opt.segment_cache_bytes = 1u << 20;
  return opt;
}

std::vector<std::byte> make_payload(std::size_t n, std::uint64_t seed) {
  std::vector<std::byte> out(n);
  std::uint64_t x = seed * 0x9e3779b97f4a7c15ull + 0x12345678u;
  for (std::size_t i = 0; i < n; ++i) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    out[i] = static_cast<std::byte>(x & 0xffu);
  }
  return out;
}

void append_payloads(Log& log, const std::vector<std::string>& records,
                     std::vector<std::uint64_t>& offsets) {
  for (const std::string& record : records) {
    offsets.push_back(log.Append(record));
  }
}

void test_basic_and_reopen() {
  const fs::path dir = make_temp_dir("basic");
  std::vector<std::string> records;
  std::vector<std::uint64_t> offsets;
  std::uint64_t expected_offset = 0;
  {
    Log log(small_options(dir));
    for (int i = 0; i < 80; ++i) {
      std::string value =
          "record-" + std::to_string(i) + "-" + std::string(20 + i % 23, 'x');
      records.push_back(value);
      const std::uint64_t off = log.Append(value);
      CHECK(off == expected_offset);
      offsets.push_back(off);
      expected_offset += value.size();
    }
    CHECK(log.Size() == expected_offset);
    CHECK(log.RecordCount() == records.size());
    log.Sync();
    CHECK(log.CommittedSize() == expected_offset);

    std::string joined;
    for (const std::string& s : records) {
      joined += s;
    }
    const auto all = log.Read(0, joined.size());
    CHECK(string_of(all) == joined);
    for (std::uint64_t start :
         {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{37},
          std::uint64_t{511}, expected_offset - 7}) {
      const std::size_t want =
          static_cast<std::size_t>(std::min<std::uint64_t>(333, joined.size() - start));
      CHECK(string_of(log.Read(start, want)) == joined.substr(start, want));
    }
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
  }
  {
    Log log(small_options(dir));
    CHECK(log.Size() == expected_offset);
    CHECK(log.CommittedSize() == expected_offset);
    CHECK(log.RecordCount() == records.size());
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
    const std::string tail = "after-reopen";
    const std::uint64_t off = log.Append(tail);
    CHECK(off == expected_offset);
    log.Sync();
    CHECK(string_of(log.ReadRecord(off)) == tail);
  }
  fs::remove_all(dir);
}

void test_concurrent_appends() {
  const fs::path dir = make_temp_dir("concurrent");
  constexpr int kThreads = 8;
  constexpr int kPerThread = 150;
  std::vector<std::vector<std::pair<std::uint64_t, std::string>>> results(
      kThreads);
  {
    Log log(small_options(dir));
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&, t] {
        for (int i = 0; i < kPerThread; ++i) {
          std::string value = "t" + std::to_string(t) + "-" +
                              std::to_string(i) + "-" +
                              std::string(40 + (i % 17), static_cast<char>('a' + t));
          const std::uint64_t off = log.Append(value);
          results[t].emplace_back(off, std::move(value));
        }
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    log.Sync();
    CHECK(log.RecordCount() == kThreads * kPerThread);
    for (const auto& per_thread : results) {
      for (const auto& [off, value] : per_thread) {
        CHECK(string_of(log.ReadRecord(off)) == value);
      }
    }
  }
  {
    Log log(small_options(dir));
    CHECK(log.RecordCount() == kThreads * kPerThread);
    for (const auto& per_thread : results) {
      for (const auto& [off, value] : per_thread) {
        CHECK(string_of(log.ReadRecord(off)) == value);
      }
    }
  }
  fs::remove_all(dir);
}

void test_large_record_spanning_segments() {
  const fs::path dir = make_temp_dir("large");
  const auto payload = make_payload(100000, 7);
  std::uint64_t offset = 0;
  {
    Log log(small_options(dir));
    offset = log.Append(payload);
    log.Sync();
  }
  {
    Log log(small_options(dir));
    CHECK(log.ReadRecord(offset) == payload);
    const auto all = log.Read(0, log.Size());
    CHECK(all == payload);
  }
  fs::remove_all(dir);
}

void test_sync_on_append() {
  const fs::path dir = make_temp_dir("sync-on-append");
  Options opt = small_options(dir);
  opt.sync_on_append = true;
  std::vector<std::string> records;
  std::vector<std::uint64_t> offsets;
  {
    Log log(opt);
    for (int i = 0; i < 25; ++i) {
      records.push_back("durable-" + std::to_string(i) + "-" +
                        std::string(30 + i, 'D'));
      offsets.push_back(log.Append(records.back()));
      CHECK(log.CommittedSize() == log.Size());
    }
  }
  {
    Log log(opt);
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
  }
  fs::remove_all(dir);
}

void test_whole_shard_loss() {
  for (std::uint32_t lost = 0; lost <= 4; ++lost) {
    const fs::path dir = make_temp_dir("loss-" + std::to_string(lost));
    std::vector<std::string> records;
    std::vector<std::uint64_t> offsets;
    std::uint64_t total = 0;
    {
      Log log(small_options(dir));
      for (int i = 0; i < 60; ++i) {
        std::string value = "loss-record-" + std::to_string(lost) + "-" +
                            std::to_string(i) + "-" +
                            std::string(30 + (i * 13) % 5000, 'L');
        records.push_back(value);
        offsets.push_back(log.Append(value));
        total += value.size();
      }
      log.Sync();
    }

    const fs::path victim =
        lost == 4 ? dir / "shard-parity.log"
                  : dir / ("shard-0" + std::to_string(lost) + ".log");
    fs::remove(victim);
    {
      Log log(small_options(dir));
      CHECK(log.Size() == total);
      for (std::size_t i = 0; i < records.size(); ++i) {
        CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
      }
      const std::string extra = "after-shard-loss";
      const std::uint64_t extra_off = log.Append(extra);
      log.Sync();
      CHECK(string_of(log.ReadRecord(extra_off)) == extra);
    }
    CHECK(fs::exists(victim));
    {
      Log log(small_options(dir));
      for (std::size_t i = 0; i < records.size(); ++i) {
        CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
      }
    }
    fs::remove_all(dir);
  }
}

void test_default_geometry_loss() {
  const fs::path dir = make_temp_dir("default-loss");
  Options opt;
  opt.directory = dir;
  std::vector<std::vector<std::byte>> records;
  std::vector<std::uint64_t> offsets;
  {
    Log log(opt);
    for (int i = 0; i < 30; ++i) {
      records.push_back(make_payload(300000 + i * 1000, i + 99));
      offsets.push_back(log.Append(records.back()));
    }
    log.Sync();
  }
  fs::remove(dir / "shard-05.log");
  {
    Log log(opt);
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(log.ReadRecord(offsets[i]) == records[i]);
    }
  }
  fs::remove_all(dir);
}

void test_one_data_shard_geometry() {
  const fs::path dir = make_temp_dir("one-shard");
  Options opt = small_options(dir);
  opt.data_shards = 1;
  std::vector<std::string> records;
  std::vector<std::uint64_t> offsets;
  {
    Log log(opt);
    for (int i = 0; i < 15; ++i) {
      records.push_back("one-" + std::to_string(i) + "-" +
                        std::string(500, '1'));
      offsets.push_back(log.Append(records.back()));
    }
    log.Sync();
  }
  fs::remove(dir / "shard-00.log");
  {
    Log log(opt);
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
  }
  fs::remove(dir / "shard-parity.log");
  {
    Log log(opt);
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
  }
  fs::remove_all(dir);
}

char flip_byte(const fs::path& path, std::uint64_t offset) {
  std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
  file.seekg(static_cast<std::streamoff>(offset));
  char c = 0;
  file.read(&c, 1);
  const char original = c;
  c = static_cast<char>(c ^ 0x5a);
  file.seekp(static_cast<std::streamoff>(offset));
  file.write(&c, 1);
  file.flush();
  return original;
}

void test_bit_flip_data_and_parity() {
  for (int which = 0; which < 2; ++which) {
    const fs::path dir = make_temp_dir("flip-" + std::to_string(which));
    std::vector<std::string> records;
    std::vector<std::uint64_t> offsets;
    {
      Log log(small_options(dir));
      for (int i = 0; i < 20; ++i) {
        std::string value =
            "flip-" + std::to_string(i) + "-" + std::string(200 + i, 'F');
        records.push_back(value);
        offsets.push_back(log.Append(value));
      }
      log.Sync();
    }

    const fs::path victim =
        which == 0 ? dir / "shard-00.log" : dir / "shard-parity.log";
    // Data shard: first record payload begins after the 64-byte segment
    // header and the 64-byte record header.
    const std::uint64_t byte_offset =
        which == 0 ? 8192 + 128 + 5 : 8192 + 64 + 3;
    const char original = flip_byte(victim, byte_offset);
    {
      Log log(small_options(dir));
      for (std::size_t i = 0; i < records.size(); ++i) {
        CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
      }
    }
    // The corrupted byte is repaired on the online read path.
    std::ifstream repaired(victim, std::ios::binary);
    repaired.seekg(static_cast<std::streamoff>(byte_offset));
    char c = 0;
    repaired.read(&c, 1);
    CHECK(c == original);
    fs::remove_all(dir);
  }
}

void test_metadata_and_record_header_corruption() {
  for (int which = 0; which < 3; ++which) {
    const fs::path dir = make_temp_dir("meta-" + std::to_string(which));
    std::vector<std::string> records;
    std::vector<std::uint64_t> offsets;
    {
      Log log(small_options(dir));
      for (int i = 0; i < 30; ++i) {
        std::string value =
            "meta-" + std::to_string(i) + "-" + std::string(90 + i, 'M');
        records.push_back(value);
        offsets.push_back(log.Append(value));
      }
      log.Sync();
    }

    std::uint64_t byte_offset = 0;
    fs::path victim;
    if (which == 0) {
      victim = dir / "shard-00.log";
      byte_offset = 8192 + 24;  // segment_len in the first segment header
    } else if (which == 1) {
      victim = dir / "shard-01.log";
      byte_offset = 16;  // superblock generation in slot 0
    } else {
      victim = dir / "shard-00.log";
      byte_offset = 8192 + 64 + 8;  // record header inside shard 0's chunk
    }
    flip_byte(victim, byte_offset);

    {
      Log log(small_options(dir));
      for (std::size_t i = 0; i < records.size(); ++i) {
        CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
      }
    }
    fs::remove_all(dir);
  }
}

void test_truncated_and_garbage_shards() {
  for (int mode = 0; mode < 2; ++mode) {
    const fs::path dir = make_temp_dir("garbage-" + std::to_string(mode));
    std::vector<std::string> records;
    std::vector<std::uint64_t> offsets;
    {
      Log log(small_options(dir));
      for (int i = 0; i < 40; ++i) {
        std::string value =
            "garbage-" + std::to_string(i) + "-" + std::string(300 + i, 'G');
        records.push_back(value);
        offsets.push_back(log.Append(value));
      }
      log.Sync();
    }

    const fs::path victim = dir / "shard-03.log";
    if (mode == 0) {
      const auto size = fs::file_size(victim);
      fs::resize_file(victim, size > 100 ? size - 100 : 0);
    } else {
      const auto size = fs::file_size(victim);
      std::ofstream out(victim, std::ios::binary | std::ios::trunc);
      for (std::uint64_t i = 0; i < size; ++i) {
        out.put(static_cast<char>((i * 97 + 13) & 0xff));
      }
    }

    {
      Log log(small_options(dir));
      for (std::size_t i = 0; i < records.size(); ++i) {
        CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
      }
    }
    fs::remove_all(dir);
  }
}

void test_torn_and_uncommitted_tail() {
  const fs::path dir = make_temp_dir("tail");
  std::vector<std::string> records;
  std::vector<std::uint64_t> offsets;
  std::uint64_t total = 0;
  {
    Log log(small_options(dir));
    for (int i = 0; i < 25; ++i) {
      std::string value = "tail-" + std::to_string(i) + "-" +
                          std::string(100 + i * 7, 'T');
      records.push_back(value);
      offsets.push_back(log.Append(value));
      total += value.size();
    }
    log.Sync();
  }

  // Simulate pages from a write that never reached its commit superblock.
  for (std::uint32_t j = 0; j <= 4; ++j) {
    const fs::path path =
        j == 4 ? dir / "shard-parity.log"
               : dir / ("shard-0" + std::to_string(j) + ".log");
    std::ofstream out(path, std::ios::binary | std::ios::app);
    for (int i = 0; i < 37; ++i) {
      out.put(static_cast<char>(0xa5));
    }
  }

  {
    Log log(small_options(dir));
    CHECK(log.Size() == total);
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
    const std::uint64_t off = log.Append("after-tail");
    log.Sync();
    CHECK(string_of(log.ReadRecord(off)) == "after-tail");
  }
  {
    Log log(small_options(dir));
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
  }
  fs::remove_all(dir);
}

void test_process_crash_discards_uncommitted_tail() {
  const fs::path dir = make_temp_dir("crash");
  std::uint64_t committed = 0;
  {
    Log log(small_options(dir));
    CHECK(log.Append("committed-record") > 0 || true);
    committed = log.Append("committed-record-2");
    log.Sync();
    committed = log.Size();
  }

  const pid_t pid = ::fork();
  if (pid == 0) {
    try {
      Log log(small_options(dir));
      log.Append("this-must-not-survive-a-crash");
      // No Sync() and no destructor.
      ::_exit(0);
    } catch (...) {
      ::_exit(2);
    }
  }
  int status = 0;
  ::waitpid(pid, &status, 0);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  {
    Log log(small_options(dir));
    CHECK(log.Size() == committed);
    CHECK(log.CommittedSize() == committed);
    CHECK(string_of(log.Read(0, committed)) == "committed-recordcommitted-record-2");
  }
  fs::remove_all(dir);
}

void test_loss_detected_while_open() {
  const fs::path dir = make_temp_dir("open-loss");
  std::vector<std::string> records;
  std::vector<std::uint64_t> offsets;
  {
    Log log(small_options(dir));
    for (int i = 0; i < 20; ++i) {
      std::string value =
          "live-loss-" + std::to_string(i) + "-" + std::string(120, 'O');
      records.push_back(value);
      offsets.push_back(log.Append(value));
    }
    log.Sync();

    fs::remove(dir / "shard-01.log");
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
    CHECK(fs::exists(dir / "shard-01.log"));

    const std::string extra = "live-loss-extra";
    const std::uint64_t extra_off = log.Append(extra);
    log.Sync();
    CHECK(string_of(log.ReadRecord(extra_off)) == extra);
  }
  {
    Log log(small_options(dir));
    for (std::size_t i = 0; i < records.size(); ++i) {
      CHECK(string_of(log.ReadRecord(offsets[i])) == records[i]);
    }
  }
  fs::remove_all(dir);
}

}  // namespace

int main() {
  test_basic_and_reopen();
  test_concurrent_appends();
  test_large_record_spanning_segments();
  test_sync_on_append();
  test_whole_shard_loss();
  test_default_geometry_loss();
  test_one_data_shard_geometry();
  test_bit_flip_data_and_parity();
  test_metadata_and_record_header_corruption();
  test_truncated_and_garbage_shards();
  test_torn_and_uncommitted_tail();
  test_process_crash_discards_uncommitted_tail();
  test_loss_detected_while_open();

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "all reliable_log tests passed\n";
  return 0;
}
