#include <atomic>
#include <array>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

#include "lve/generation_barrier.hpp"
#include "test_check.hpp"

using namespace lve;

namespace {

struct Payload {
  int value = 0;
  std::array<char, 64> padding{};
};

int test_grace_blocks_until_scope_exits() {
  GenerationBarrier barrier;
  GenerationBarrier::Reader reader(barrier);
  std::atomic<bool> scope_entered{false};
  std::atomic<bool> scope_finished{false};
  std::atomic<bool> grace_finished{false};

  std::thread reader_thread([&] {
    GenerationBarrier::ReadScope scope = reader.enter();
    scope_entered.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    scope_finished.store(true, std::memory_order_release);
  });

  for (int waited = 0; waited < 100 && !scope_entered.load(std::memory_order_acquire); ++waited) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  LVE_REQUIRE(scope_entered.load());

  std::thread reclaimer_thread([&] {
    barrier.wait_grace();
    grace_finished.store(true, std::memory_order_release);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  LVE_REQUIRE(!grace_finished.load(std::memory_order_acquire));
  reader_thread.join();
  reclaimer_thread.join();
  LVE_REQUIRE(scope_finished.load());
  LVE_REQUIRE(grace_finished.load());
  return 0;
}

int test_atomic_pointer_reclamation_stress() {
  constexpr std::size_t reader_count = 8;
  constexpr int replacement_count = 48;

  GenerationBarrier barrier;
  std::vector<std::unique_ptr<GenerationBarrier::Reader>> readers;
  readers.reserve(reader_count);
  for (std::size_t index = 0; index < reader_count; ++index) {
    readers.push_back(std::make_unique<GenerationBarrier::Reader>(barrier));
  }

  std::atomic<Payload*> current{new Payload{0}};
  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> observed_checksum{0};
  std::atomic<int> failures{0};

  std::vector<std::thread> threads;
  threads.reserve(reader_count);
  for (std::size_t index = 0; index < reader_count; ++index) {
    threads.emplace_back([&, index] {
      std::uint64_t local_checksum = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        {
          GenerationBarrier::ReadScope scope = readers[index]->enter();
          Payload* payload = current.load(std::memory_order_acquire);
          if (payload == nullptr) {
            failures.fetch_add(1, std::memory_order_relaxed);
            break;
          }
          local_checksum += static_cast<std::uint64_t>(payload->value);
          std::this_thread::yield();
        }
      }
      observed_checksum.fetch_add(local_checksum, std::memory_order_relaxed);
    });
  }

  for (int version = 1; version <= replacement_count; ++version) {
    Payload* replacement = new Payload{version};
    Payload* old = current.exchange(replacement, std::memory_order_acq_rel);
    barrier.wait_grace();
    delete old;
  }

  stop.store(true, std::memory_order_release);
  for (std::thread& thread : threads) {
    thread.join();
  }

  LVE_REQUIRE(failures.load() == 0);
  delete current.load(std::memory_order_acquire);
  std::cout << "barrier pointer stress completed, checksum="
            << observed_checksum.load() << '\n';
  return 0;
}

}  // namespace

int main() {
  try {
    test_grace_blocks_until_scope_exits();
    test_atomic_pointer_reclamation_stress();
    std::cout << "lve_test_generation_barrier: OK\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "lve_test_generation_barrier failed: " << error.what() << '\n';
    return 1;
  }
}
