#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#include "lve/crash_hooks.hpp"
#include "lve/crash_reconciler.hpp"
#include "lve/file_util.hpp"
#include "lve/large_value_engine.hpp"
#include "test_check.hpp"

using namespace lve;

namespace {

constexpr Key kPowerKeyBase = 7000;
constexpr std::size_t kPowerKeyCount = 5;

std::vector<std::byte> expected_power_value(Key key) {
  return lve_test::make_pattern(key, 4096U + static_cast<std::size_t>(key % 5U) * 257U);
}

void setup_fixture(const std::filesystem::path& directory) {
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  std::filesystem::create_directories(directory, error);
  std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
  for (std::size_t index = 0; index < kPowerKeyCount; ++index) {
    const Key key = kPowerKeyBase + static_cast<Key>(index);
    engine->put(key, expected_power_value(key));
  }
  engine->close();
}

int run_power_child(const std::filesystem::path& directory, std::uint64_t target_index) {
  CrashHooks::instance().set_hook(
      [directory, target_index](std::string_view phase, std::uint64_t index) {
        if (index != target_index) {
          return;
        }
        {
          std::ofstream marker(directory / "crash-point.txt", std::ios::trunc);
          marker << index << ' ' << phase << '\n';
        }
        std::cerr << "[power-child] simulated power cut at hook " << index << " " << phase
                  << '\n';
        std::cerr.flush();
        _exit(42);
      });

  try {
    std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
    const MigrationResult result = engine->migrate_segment(1);
    std::cout << "[power-child] clean migration moved=" << result.moved_keys << '\n';
    engine->close();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "[power-child] failure: " << error.what() << '\n';
    return 1;
  }
}

void verify_power_keys(const LargeValueEngine& engine, GenerationBarrier::Reader& reader) {
  for (std::size_t index = 0; index < kPowerKeyCount; ++index) {
    const Key key = kPowerKeyBase + static_cast<Key>(index);
    std::unique_ptr<ValuePin> pin = engine.pin(key, reader);
    LVE_REQUIRE(pin != nullptr);
    const std::vector<std::byte> value = pin->read_verified();
    LVE_REQUIRE(lve_test::matches_pattern(key, value));
  }
  LVE_REQUIRE(engine.active_bitmap().active_count() == kPowerKeyCount);
}

int test_every_crash_hook() {
  const std::filesystem::path root = lve_test::unique_directory("power-loss-hooks");
  constexpr std::uint64_t kMaximumTargets = 160;
  std::uint64_t target = 0;

  for (; target < kMaximumTargets; ++target) {
    const std::filesystem::path directory = root / ("case-" + std::to_string(target));
    setup_fixture(directory);

    const pid_t child = fork();
    if (child == 0) {
      execl("/proc/self/exe", "lve_test_power_loss", "--power-child",
            directory.c_str(), std::to_string(target).c_str(), static_cast<char*>(nullptr));
      _exit(127);
    }

    int status = 0;
    if (::waitpid(child, &status, 0) < 0) {
      throw LveError(std::string("waitpid failed: ") + std::strerror(errno));
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
      std::cout << "power hook boundary after target=" << target << '\n';
      break;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 42) {
      throw LveError("unexpected child status for target " + std::to_string(target) +
                     ": raw=" + std::to_string(status));
    }

    std::string crash_phase = "unknown";
    if (std::ifstream marker(directory / "crash-point.txt"); marker.is_open()) {
      std::uint64_t marker_index = 0;
      marker >> marker_index >> crash_phase;
    }

    ReconciledState recovered = CrashReconciler::reconcile(directory);
    LVE_REQUIRE(recovered.report.missing_active_records.empty());

    std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
    GenerationBarrier::Reader reader(engine->barrier());
    verify_power_keys(*engine, reader);

    // Resume from the reconciled mixed-generation state by moving every current
    // reference into one fresh segment and reclaiming all source files.
    const MigrationResult resume = engine->migrate_all_active();
    LVE_REQUIRE(resume.moved_keys == kPowerKeyCount);
    verify_power_keys(*engine, reader);
    engine->close();

    std::cout << "crash target " << target << " (" << crash_phase
              << ") reconciled and resumed\n";
  }
  LVE_REQUIRE(target < kMaximumTargets);
  return 0;
}

int test_bitmap_loss_and_corruption() {
  const std::filesystem::path directory = lve_test::unique_directory("power-bitmap-loss");
  setup_fixture(directory);

  std::filesystem::remove(directory / "meta" / "active.bitmap");
  ReconciledState rebuilt = CrashReconciler::reconcile(directory);
  LVE_REQUIRE(rebuilt.report.bitmap_snapshot_present == false);
  LVE_REQUIRE(rebuilt.report.bitmap_repaired);
  LVE_REQUIRE(rebuilt.report.active_records == kPowerKeyCount);
  {
    std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
    GenerationBarrier::Reader reader(engine->barrier());
    verify_power_keys(*engine, reader);
    engine->close();
  }

  const std::filesystem::path bitmap_path = directory / "meta" / "active.bitmap";
  std::vector<std::byte> bitmap_bytes = lve::file_util::read_all(bitmap_path);
  if (!bitmap_bytes.empty()) {
    bitmap_bytes[10] = static_cast<std::byte>(
        std::to_integer<unsigned char>(bitmap_bytes[10]) ^ 0xA5U);
    lve::file_util::write_atomic(bitmap_path, bitmap_bytes);
  }
  ReconciledState corrupt_recovered = CrashReconciler::reconcile(directory);
  LVE_REQUIRE(corrupt_recovered.report.bitmap_snapshot_valid == false);
  LVE_REQUIRE(corrupt_recovered.report.active_records == kPowerKeyCount);
  {
    std::unique_ptr<LargeValueEngine> engine = LargeValueEngine::open(directory);
    GenerationBarrier::Reader reader(engine->barrier());
    verify_power_keys(*engine, reader);
    engine->close();
  }
  std::cout << "bitmap loss/corruption reconciliation: OK\n";
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::string(argv[1]) == "--power-child") {
    if (argc != 4) {
      std::cerr << "usage: lve_test_power_loss --power-child <dir> <target>\n";
      return 2;
    }
    return run_power_child(argv[2], std::strtoull(argv[3], nullptr, 10));
  }

  try {
    test_every_crash_hook();
    test_bitmap_loss_and_corruption();
    std::cout << "lve_test_power_loss: OK\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "lve_test_power_loss failed: " << error.what() << '\n';
    return 1;
  }
}
