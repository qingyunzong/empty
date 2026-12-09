#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "lve/crash_hooks.hpp"
#include "lve/large_value_engine.hpp"
#include "test_check.hpp"

using namespace lve;

namespace {

constexpr Key kKeyBase = 5000;
constexpr std::size_t kKeyValueSize = 32U * 1024U;
constexpr std::size_t kKeyCount = 16;

void verify_all_keys(const LargeValueEngine& engine, GenerationBarrier::Reader& reader) {
  for (std::size_t index = 0; index < kKeyCount; ++index) {
    const Key key = kKeyBase + static_cast<Key>(index);
    std::unique_ptr<ValuePin> pin = engine.pin(key, reader);
    LVE_REQUIRE(pin != nullptr);
    const std::vector<std::byte> value = pin->read_verified();
    LVE_REQUIRE(lve_test::matches_pattern(key, value));
  }
}

int test_persistence_and_segment_migration() {
  const std::filesystem::path directory = lve_test::unique_directory("engine-persist");
  {
    std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
    for (std::size_t index = 0; index < kKeyCount; ++index) {
      const Key key = kKeyBase + static_cast<Key>(index);
      engine->put(key, lve_test::make_pattern(key, kKeyValueSize));
    }
    const std::vector<Key> keys = engine->keys();
    LVE_REQUIRE(keys.size() == kKeyCount);
    for (std::size_t index = 1; index < keys.size(); ++index) {
      LVE_REQUIRE(keys[index - 1] < keys[index]);
    }
    engine->close();
  }

  {
    std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
    GenerationBarrier::Reader reader(engine->barrier());
    verify_all_keys(*engine, reader);

    const MigrationResult result = engine->migrate_segment(1);
    LVE_REQUIRE(result.moved_keys == kKeyCount);
    LVE_REQUIRE(result.destination_segment == 2);
    LVE_REQUIRE(result.reclaimed_segments.size() == 1);
    LVE_REQUIRE(result.reclaimed_segments.front() == 1);
    verify_all_keys(*engine, reader);
    LVE_REQUIRE(engine->active_bitmap().active_count() == kKeyCount);
    for (std::size_t index = 0; index < kKeyCount; ++index) {
      const Key key = kKeyBase + static_cast<Key>(index);
      const std::vector<std::byte> value = engine->get_verified(key);
      LVE_REQUIRE(lve_test::matches_pattern(key, value));
    }
    LVE_REQUIRE(engine->barrier().reader_slot_count() == 1);
    engine->close();
  }

  std::error_code error;
  LVE_REQUIRE(!std::filesystem::exists(directory / "segments" / "segment-1.log", error));
  LVE_REQUIRE(std::filesystem::exists(directory / "segments" / "segment-2.log", error));
  return 0;
}

int test_concurrent_readers_and_migrations() {
  const std::uint64_t migration_count = lve_test::environment_u64("LVE_RACE_MIGRATIONS", 16);
  const std::uint64_t reader_count = lve_test::environment_u64("LVE_RACE_READERS", 8);
  const std::filesystem::path directory = lve_test::unique_directory("engine-concurrent");

  std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
  for (std::size_t index = 0; index < kKeyCount; ++index) {
    const Key key = kKeyBase + static_cast<Key>(index);
    engine->put(key, lve_test::make_pattern(key, kKeyValueSize));
  }

  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> successful_reads{0};
  std::atomic<int> failures{0};
  std::vector<std::unique_ptr<GenerationBarrier::Reader>> readers;
  readers.reserve(static_cast<std::size_t>(reader_count));
  for (std::uint64_t index = 0; index < reader_count; ++index) {
    readers.push_back(std::make_unique<GenerationBarrier::Reader>(engine->barrier()));
  }

  std::vector<std::thread> reader_threads;
  reader_threads.reserve(static_cast<std::size_t>(reader_count));
  for (std::uint64_t reader_index = 0; reader_index < reader_count; ++reader_index) {
    reader_threads.emplace_back([&, reader_index] {
      GenerationBarrier::Reader& reader = *readers[static_cast<std::size_t>(reader_index)];
      std::uint64_t local_reads = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        const Key key = kKeyBase +
                        static_cast<Key>(local_reads + reader_index) % static_cast<Key>(kKeyCount);
        try {
          std::unique_ptr<ValuePin> pin = engine->pin(key, reader);
          if (pin == nullptr) {
            failures.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
          const std::vector<std::byte> value = pin->read_verified();
          if (!lve_test::matches_pattern(key, value)) {
            failures.fetch_add(1, std::memory_order_relaxed);
          } else {
            ++local_reads;
          }
        } catch (const std::exception&) {
          failures.fetch_add(1, std::memory_order_relaxed);
        }
      }
      successful_reads.fetch_add(local_reads, std::memory_order_relaxed);
    });
  }

  for (std::uint64_t migration_index = 0; migration_index < migration_count; ++migration_index) {
    const MigrationResult result = engine->migrate_all_active();
    LVE_REQUIRE(result.moved_keys == kKeyCount);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  stop.store(true, std::memory_order_release);
  for (std::thread& thread : reader_threads) {
    thread.join();
  }

  LVE_REQUIRE(failures.load() == 0);
  GenerationBarrier::Reader main_reader(engine->barrier());
  verify_all_keys(*engine, main_reader);
  const MigrationResult final_result = engine->migrate_all_active();
  LVE_REQUIRE(final_result.moved_keys == kKeyCount);
  verify_all_keys(*engine, main_reader);
  engine->close();

  std::cout << "concurrent race completed: reads=" << successful_reads.load()
            << ", migrations=" << migration_count << ", readers=" << reader_count << '\n';
  return 0;
}

int test_stale_pin_blocks_reclamation() {
  const std::filesystem::path directory = lve_test::unique_directory("engine-stale-pin");
  constexpr Key key = 919191;
  const std::vector<std::byte> expected = lve_test::make_pattern(key, 256U * 1024U);

  std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
  engine->put(key, expected);

  GenerationBarrier::Reader reader(engine->barrier());
  std::unique_ptr<ValuePin> stale_pin = engine->pin(key, reader);
  LVE_REQUIRE(stale_pin != nullptr);
  LVE_REQUIRE(lve_test::matches_pattern(key, stale_pin->read_verified()));

  std::atomic<bool> grace_entered{false};
  CrashHooks::instance().set_hook(
      [&](std::string_view phase, std::uint64_t) {
        if (phase == "migration:before_grace") {
          grace_entered.store(true, std::memory_order_release);
        }
      });

  std::atomic<bool> migration_failed{false};
  std::string migration_error;
  std::thread migration_thread([&] {
    try {
      const MigrationResult result = engine->migrate_all_active();
      LVE_REQUIRE(result.moved_keys == 1);
    } catch (const std::exception& error) {
      migration_failed.store(true, std::memory_order_release);
      migration_error = error.what();
    }
  });

  for (int waited = 0; waited < 500 && !grace_entered.load(); ++waited) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  LVE_REQUIRE(grace_entered.load());

  for (int iteration = 0; iteration < 24; ++iteration) {
    const std::vector<std::byte> old_value = stale_pin->read_verified();
    LVE_REQUIRE(lve_test::matches_pattern(key, old_value));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  stale_pin.reset();
  migration_thread.join();
  CrashHooks::instance().clear();
  LVE_REQUIRE(!migration_failed.load());

  const std::vector<std::byte> current = engine->get_verified(key);
  LVE_REQUIRE(lve_test::matches_pattern(key, current));
  engine->close();
  std::cout << "stale pin grace protection: OK\n";
  return 0;
}

}  // namespace

int main() {
  try {
    test_persistence_and_segment_migration();
    test_concurrent_readers_and_migrations();
    test_stale_pin_blocks_reclamation();
    std::cout << "lve_test_engine_race: OK\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "lve_test_engine_race failed: " << error.what() << '\n';
    return 1;
  }
}
