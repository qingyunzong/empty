#include "wtx/hazard.hpp"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

using wtx::HazardRegistry;

static void test_single_thread_slots() {
  HazardRegistry reg;
  int a = 0;
  int b = 0;
  int c = 0;
  {
    auto g1 = reg.acquire();
    auto g2 = reg.acquire();
    auto g3 = reg.acquire();
    assert(g1.valid() && g2.valid() && g3.valid());
    g1.protect(&a);
    g2.protect(&b);
    g3.protect(&c);
    assert(reg.is_hazardous(&a));
    assert(reg.is_hazardous(&b));
    assert(reg.is_hazardous(&c));
    assert(reg.active_slots() == 3);
    g2.reset();
    assert(!reg.is_hazardous(&b));
    assert(reg.is_hazardous(&a));
    // Move semantics: ownership transfers, pointer stays protected.
    auto g4 = std::move(g1);
    assert(!g1.valid());
    assert(reg.is_hazardous(&a));
    (void)g4;
  }
  assert(!reg.is_hazardous(&a));
  assert(!reg.is_hazardous(&c));
  assert(reg.active_slots() == 0);
  std::puts("ok: single-thread multi-slot acquire/release");
}

static void test_slot_exhaustion() {
  HazardRegistry reg;
  std::vector<HazardRegistry::Guard> guards;
  guards.reserve(HazardRegistry::kMaxSlots);
  for (std::size_t i = 0; i < HazardRegistry::kMaxSlots; ++i) {
    auto g = reg.try_acquire();
    assert(g.valid());
    guards.push_back(std::move(g));
  }
  auto overflow = reg.try_acquire();
  assert(!overflow.valid());
  guards.clear();
  assert(reg.active_slots() == 0);
  std::puts("ok: slot exhaustion handled gracefully");
}

static void test_concurrent_visibility() {
  HazardRegistry reg;
  int shared = 0;
  std::atomic<bool> protected_now{false};
  std::atomic<bool> release{false};
  std::atomic<bool> mismatch{false};

  std::thread holder([&] {
    auto g = reg.acquire();
    g.protect(&shared);
    protected_now.store(true, std::memory_order_release);
    while (!release.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });
  while (!protected_now.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  // Scanner thread: while the holder is active, the pointer must always be
  // reported hazardous.
  std::thread scanner([&] {
    while (!release.load(std::memory_order_acquire)) {
      if (!reg.is_hazardous(&shared)) {
        mismatch.store(true, std::memory_order_release);
      }
    }
  });
  for (int i = 0; i < 1000; ++i) {
    assert(reg.is_hazardous(&shared));
  }
  release.store(true, std::memory_order_release);
  holder.join();
  scanner.join();
  assert(!mismatch.load());
  assert(!reg.is_hazardous(&shared));
  std::puts("ok: concurrent protect/scan visibility");
}

static void test_many_threads_many_slots() {
  HazardRegistry reg;
  constexpr int kThreads = 8;
  constexpr int kSlotsPerThread = 4;
  constexpr int kIters = 2000;
  std::atomic<bool> stop{false};
  std::atomic<int> errors{0};
  int pool[kThreads * kSlotsPerThread] = {};

  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < kIters; ++i) {
        std::vector<HazardRegistry::Guard> guards;
        for (int s = 0; s < kSlotsPerThread; ++s) {
          auto g = reg.acquire();
          g.protect(&pool[t * kSlotsPerThread + s]);
          guards.push_back(std::move(g));
        }
        for (int s = 0; s < kSlotsPerThread; ++s) {
          if (!reg.is_hazardous(&pool[t * kSlotsPerThread + s])) {
            errors.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  assert(errors.load() == 0);
  assert(reg.active_slots() == 0);
  std::puts("ok: many threads x multiple slots");
}

int main() {
  test_single_thread_slots();
  test_slot_exhaustion();
  test_concurrent_visibility();
  test_many_threads_many_slots();
  std::puts("test_hazard: all passed");
  return 0;
}
