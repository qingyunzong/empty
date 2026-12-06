#include "dht/dht.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "test_util.hpp"

using namespace dht;

namespace {

constexpr int kFiles = 24;
constexpr int kWriters = 4;
constexpr int kAppendsPerWriter = 120;

std::string chunk_of(int writer, int sequence) {
  // Fixed 8-byte record so payload size proves no lost/duplicated bytes.
  char buffer[9];
  std::snprintf(buffer, sizeof(buffer), "w%02d-%04d", writer, sequence);
  return std::string(buffer, 8U);
}

}  // namespace

DHT_TEST(concurrent_appends_during_rebalance_lose_no_data) {
  DhtVolume volume(3U);
  std::vector<std::string> paths;
  paths.reserve(kFiles);
  for (int index = 0; index < kFiles; ++index) {
    const std::string path = "conc-" + std::to_string(index) + ".dat";
    DHT_REQUIRE_STATUS(volume.create(path).status, OpStatus::kOk);
    paths.push_back(path);
  }
  volume.add_bricks(2U);  // trigger mismatched cached/hashed subvolumes
  DHT_REQUIRE(volume.check_layout().healthy());

  std::atomic<bool> stop_writers{false};
  std::atomic<int> busy_retries_seen{0};
  volume.set_migration_hook(
      [&](const std::string&) { std::this_thread::yield(); });

  std::vector<std::thread> writers;
  writers.reserve(kWriters);
  for (int writer = 0; writer < kWriters; ++writer) {
    writers.emplace_back([&, writer] {
      for (int sequence = 0; sequence < kAppendsPerWriter; ++sequence) {
        const std::string& path =
            paths[static_cast<std::size_t>((writer + sequence) % kFiles)];
        OpResult result = volume.append(path, chunk_of(writer, sequence));
        int backoff = 0;
        while (result.status == OpStatus::kBusy && backoff < 100) {
          ++busy_retries_seen;
          std::this_thread::yield();
          result = volume.append(path, chunk_of(writer, sequence));
          ++backoff;
        }
        DHT_REQUIRE_STATUS(result.status, OpStatus::kOk);
      }
    });
  }

  // Run rebalance repeatedly while writers are still mutating payloads.
  Rebalancer rebalancer(volume);
  int rounds = 0;
  while (!stop_writers.load()) {
    RebalanceStats stats = rebalancer.run();
    ++rounds;
    if (stats.retried_busy == 0U && rounds >= 2) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (rounds > 200) {
      break;
    }
  }

  for (std::thread& writer : writers) {
    writer.join();
  }
  stop_writers.store(true);

  // Final drain: every file must now live on its hashed brick.
  RebalanceStats final_stats = rebalancer.run();
  DHT_REQUIRE(volume.check_layout().healthy());
  DHT_REQUIRE_EQ(volume.total_staging_objects(), 0U);

  const std::size_t expected_bytes =
      static_cast<std::size_t>(kWriters) *
      static_cast<std::size_t>(kAppendsPerWriter) * 8U;
  std::size_t total_bytes = 0U;

  for (const std::string& path : paths) {
    OpResult lookup = volume.lookup(path);
    DHT_REQUIRE_STATUS(lookup.status, OpStatus::kOk);
    DHT_REQUIRE_EQ(lookup.location.cached, lookup.location.hashed);
    DHT_REQUIRE_EQ(volume.count_data_copies(path), 1U);  // no ghost copies

    ReadOutcome read = volume.read(path);
    DHT_REQUIRE_STATUS(read.status, OpStatus::kOk);
    const std::string& payload = read.object->payload;
    DHT_REQUIRE_EQ(payload.size() % 8U, 0U);
    total_bytes += payload.size();

    // Every 8-byte record must be a well-formed chunk (no torn writes).
    for (std::size_t offset = 0U; offset + 8U <= payload.size();
         offset += 8U) {
      const std::string record = payload.substr(offset, 8U);
      DHT_REQUIRE(record.at(0) == 'w');
      DHT_REQUIRE(record.at(3) == '-');
    }
  }

  // Zero data loss: the union of all appends is fully present.
  DHT_REQUIRE_EQ(total_bytes, expected_bytes);
  (void)busy_retries_seen;
  (void)final_stats;
}

DHT_TEST(concurrent_rename_and_rebalance_keep_single_owner) {
  DhtVolume volume(4U);
  for (int index = 0; index < 16; ++index) {
    volume.create("mv-" + std::to_string(index));
  }
  volume.add_bricks(2U);

  std::atomic<bool> stop{false};
  std::thread renamer([&] {
    int tag = 0;
    while (!stop.load()) {
      const int index = tag % 16;
      const std::string from =
          (tag % 2 == 0) ? "mv-" + std::to_string(index)
                         : "mvx-" + std::to_string(index);
      const std::string to =
          (tag % 2 == 0) ? "mvx-" + std::to_string(index)
                         : "mv-" + std::to_string(index);
      OpResult result = volume.rename(from, to);
      DHT_REQUIRE(result.status == OpStatus::kOk ||
                  result.status == OpStatus::kNotFound ||
                  result.status == OpStatus::kExists);
      ++tag;
      if (tag >= 400) {
        break;
      }
    }
  });

  Rebalancer rebalancer(volume);
  RebalanceStats stats;
  for (int round = 0; round < 50; ++round) {
    stats = rebalancer.run();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  stop.store(true);
  renamer.join();
  stats = rebalancer.run();

  std::set<std::string> live;
  for (int index = 0; index < 16; ++index) {
    const std::string a = "mv-" + std::to_string(index);
    const std::string b = "mvx-" + std::to_string(index);
    const bool has_a = volume.lookup(a).status == OpStatus::kOk;
    const bool has_b = volume.lookup(b).status == OpStatus::kOk;
    DHT_REQUIRE(has_a != has_b);  // exactly one logical name survives
    if (has_a) {
      DHT_REQUIRE_EQ(volume.count_data_copies(a), 1U);
      live.insert(a);
    } else {
      DHT_REQUIRE_EQ(volume.count_data_copies(b), 1U);
      live.insert(b);
    }
  }
  DHT_REQUIRE_EQ(live.size(), 16U);
  DHT_REQUIRE_EQ(volume.total_staging_objects(), 0U);
}

DHT_TEST_MAIN()
