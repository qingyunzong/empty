#include "dht/dht.hpp"

#include <atomic>
#include <stdexcept>
#include <string>

#include "test_util.hpp"

using namespace dht;

namespace {

constexpr int kFileCount = 400;

// Among files created before expansion, return one whose cached and hashed
// bricks now differ (i.e. rebalance actually has work to do).
std::string find_mismatched_name(DhtVolume& volume, std::size_t count) {
  for (std::size_t index = 0U; index < count; ++index) {
    const std::string path = "move-" + std::to_string(index) + ".log";
    if (volume.cached_subvol(path).value() != volume.hashed_subvol(path)) {
      return path;
    }
  }
  throw std::runtime_error("no mismatched file after expansion");
}

void seed_move_files(DhtVolume& volume, std::size_t count) {
  for (std::size_t index = 0U; index < count; ++index) {
    volume.create("move-" + std::to_string(index) + ".log");
  }
}

void seed_files(DhtVolume& volume, int count) {
  for (int index = 0; index < count; ++index) {
    const std::string path = "rb-" + std::to_string(index) + ".log";
    DHT_REQUIRE_STATUS(volume.create(path).status, OpStatus::kOk);
    DHT_REQUIRE_STATUS(
        volume.append(path, "seed:" + std::to_string(index) + ";").status,
        OpStatus::kOk);
  }
}

}  // namespace

DHT_TEST(rebalance_moves_every_file_to_hashed_brick) {
  DhtVolume volume(2U);
  seed_files(volume, kFileCount);
  volume.add_bricks(2U);  // 2 -> 4 bricks, layout generation bumps
  DHT_REQUIRE(volume.check_layout().healthy());

  int mismatched_before = 0;
  for (int index = 0; index < kFileCount; ++index) {
    const std::string path = "rb-" + std::to_string(index) + ".log";
    if (volume.cached_subvol(path).value() != volume.hashed_subvol(path)) {
      ++mismatched_before;
    }
  }
  DHT_REQUIRE(mismatched_before > 0);

  Rebalancer rebalancer(volume);
  RebalanceStats stats = rebalancer.run();
  DHT_REQUIRE_EQ(stats.migrated, static_cast<std::size_t>(mismatched_before));
  DHT_REQUIRE_EQ(volume.total_staging_objects(), 0U);
  DHT_REQUIRE_EQ(volume.total_linkto_objects(), 0U);

  for (int index = 0; index < kFileCount; ++index) {
    const std::string path = "rb-" + std::to_string(index) + ".log";
    OpResult lookup = volume.lookup(path);
    DHT_REQUIRE_STATUS(lookup.status, OpStatus::kOk);
    DHT_REQUIRE(!lookup.location.forwarded());
    DHT_REQUIRE_EQ(lookup.location.cached, lookup.location.hashed);
    DHT_REQUIRE_EQ(volume.count_data_copies(path), 1U);
    ReadOutcome read = volume.read(path);
    DHT_REQUIRE_EQ(read.object->payload,
                   "seed:" + std::to_string(index) + ";");
  }
}

DHT_TEST(rebalance_aborts_on_concurrent_append_then_resyncs) {
  DhtVolume volume(2U);
  seed_move_files(volume, 300U);
  volume.add_bricks(1U);

  const std::string path = find_mismatched_name(volume, 300U);
  DHT_REQUIRE(volume.cached_subvol(path).value() !=
              volume.hashed_subvol(path));
  volume.append(path, "v0;");

  std::atomic<bool> appended{false};
  volume.set_migration_hook([&](const std::string& hooked) {
    if (hooked == path && !appended.exchange(true)) {
      DHT_REQUIRE_STATUS(volume.append(hooked, "race;").status,
                         OpStatus::kOk);
    }
  });

  OpResult first = volume.migrate_file(path);
  DHT_REQUIRE(appended.load());
  DHT_REQUIRE_STATUS(first.status, OpStatus::kBusy);
  DHT_REQUIRE_EQ(volume.total_staging_objects(), 0U);
  DHT_REQUIRE_EQ(volume.count_data_copies(path), 1U);

  volume.set_migration_hook(nullptr);
  OpResult second = volume.migrate_file(path);
  DHT_REQUIRE_STATUS(second.status, OpStatus::kOk);
  DHT_REQUIRE_EQ(second.location.cached, second.location.hashed);

  ReadOutcome read = volume.read(path);
  DHT_REQUIRE_EQ(read.object->payload, std::string("v0;race;"));
  DHT_REQUIRE_EQ(volume.count_data_copies(path), 1U);
  DHT_REQUIRE_EQ(volume.total_linkto_objects(), 0U);
}

DHT_TEST(rebalance_recovers_crash_leftover_staging) {
  DhtVolume volume(2U);
  seed_move_files(volume, 300U);
  volume.add_bricks(1U);
  const std::string path = find_mismatched_name(volume, 300U);

  // Stage then "crash" before commit: a hidden staging object must remain.
  volume.set_crash_before_commit(true);
  OpResult crashed = volume.migrate_file(path);
  DHT_REQUIRE_STATUS(crashed.status, OpStatus::kBusy);
  volume.set_crash_before_commit(false);
  DHT_REQUIRE(volume.total_staging_objects() >= 1U);

  Rebalancer rebalancer(volume);
  const std::size_t recovered = rebalancer.recover();
  DHT_REQUIRE(recovered >= 1U);
  DHT_REQUIRE_EQ(volume.total_staging_objects(), 0U);

  RebalanceStats stats = rebalancer.run();
  DHT_REQUIRE_EQ(stats.staging_purged, 0U);
  DHT_REQUIRE_EQ(volume.count_data_copies(path), 1U);
}

DHT_TEST(rebalance_converges_across_multiple_expansions) {
  DhtVolume volume(2U);
  seed_files(volume, 100);
  for (std::size_t extra = 0U; extra < 3U; ++extra) {
    volume.add_bricks(1U);
    RebalanceStats stats = Rebalancer(volume).run();
    DHT_REQUIRE(volume.check_layout().healthy());
    DHT_REQUIRE_EQ(volume.total_staging_objects(), 0U);
    for (int index = 0; index < 100; ++index) {
      const std::string path = "rb-" + std::to_string(index) + ".log";
      DHT_REQUIRE_EQ(volume.cached_subvol(path).value(),
                     volume.hashed_subvol(path));
      DHT_REQUIRE_EQ(volume.count_data_copies(path), 1U);
    }
    (void)stats;
  }
}

DHT_TEST_MAIN()
