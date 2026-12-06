#include <atomic>
#include <chrono>
#include <set>
#include <thread>
#include <vector>

#include "blkmq/tags.hpp"
#include "test_framework.hpp"

using namespace blkmq;
using namespace std::chrono_literals;

TF_TEST(sbitmap_exhaust_and_unique) {
  SbitmapQueue q({/*nr_tags=*/100U, /*reserved=*/0U, /*wake_batch=*/4U});
  std::set<int> held;
  for (int i = 0; i < 100; ++i) {
    int tag = q.try_allocate(static_cast<unsigned>(i) % 8U);
    TF_REQUIRE(tag != SbitmapQueue::kNoTag);
    TF_CHECK(held.insert(tag).second);  // no duplicate tag
  }
  TF_CHECK(q.try_allocate(0U) == SbitmapQueue::kNoTag);
  TF_CHECK(q.allocated_count() == 100U);
  for (int tag : held) q.put(tag);
  TF_CHECK(q.allocated_count() == 0U);
}

TF_TEST(sbitmap_reserved_pool_isolation) {
  // 64 normal + 16 reserved => tags [0,64) and [64,80).
  SbitmapQueue q({80U, 16U, 8U});
  std::set<int> normal;
  for (int i = 0; i < 64; ++i) {
    int tag = q.try_allocate(0U, false, false);
    TF_REQUIRE(tag >= 0 && tag < 64);
    normal.insert(tag);
  }
  TF_CHECK(normal.size() == 64U);
  TF_CHECK(q.try_allocate(0U) == SbitmapQueue::kNoTag);

  // The reserved segment is independently available to sync readers.
  std::set<int> reserved;
  for (int i = 0; i < 16; ++i) {
    int tag = q.try_allocate(0U, false, true);
    TF_REQUIRE(tag >= 64 && tag < 80);
    reserved.insert(tag);
  }
  TF_CHECK(reserved.size() == 16U);
  TF_CHECK(q.try_allocate(0U, false, true) == SbitmapQueue::kNoTag);
  for (int t : normal) q.put(t);
  for (int t : reserved) q.put(t);
  TF_CHECK(q.allocated_count() == 0U);
}

TF_TEST(sbitmap_shallow_depth_caps_async_writes) {
  SbitmapQueue q({64U, 0U, 8U});
  q.set_shallow_depth(16U);
  unsigned shallow_got = 0U;
  while (q.try_allocate(0U, /*shallow=*/true) != SbitmapQueue::kNoTag) {
    ++shallow_got;
  }
  TF_CHECK(shallow_got == 16U);  // async writes capped at shallow depth

  // Full-depth (sync read) allocation still reaches the remaining headroom.
  unsigned full_got = 0U;
  while (q.try_allocate(1U, /*shallow=*/false) != SbitmapQueue::kNoTag) {
    ++full_got;
  }
  TF_CHECK(full_got == 48U);
  TF_CHECK(q.allocated_count() == 64U);

  // Dynamically raise the shallow cap and confirm it takes effect.
  for (unsigned i = 0; i < 64U; ++i) q.put(static_cast<int>(i));
  q.set_shallow_depth(40U);
  shallow_got = 0U;
  while (q.try_allocate(0U, true) != SbitmapQueue::kNoTag) ++shallow_got;
  TF_CHECK(shallow_got == 40U);
}

TF_TEST(sbitmap_concurrent_no_duplicates) {
  constexpr unsigned kTags = 256U;
  constexpr unsigned kThreads = 8U;
  constexpr unsigned kRounds = 20000U;
  SbitmapQueue q({kTags, 0U, 16U});
  std::atomic<bool> stop{false};
  std::atomic<unsigned long long> duplicate_attempts{0};
  std::atomic<unsigned long long> total_ops{0};

  // Ownership matrix: owner[tag] == thread id + 1 while held, 0 when free.
  std::vector<std::atomic<unsigned>> owner(kTags);
  for (auto& a : owner) a.store(0U);

  std::vector<std::thread> workers;
  for (unsigned tid = 0; tid < kThreads; ++tid) {
    workers.emplace_back([&, tid] {
      const unsigned me = tid + 1U;
      std::vector<int> mine;
      mine.reserve(kTags);
      unsigned rounds = 0U;
      while (!stop.load(std::memory_order_relaxed)) {
        int tag = q.try_allocate(tid, (rounds & 1U) == 0U, false);
        if (tag != SbitmapQueue::kNoTag) {
          unsigned expected = 0U;
          if (!owner[static_cast<unsigned>(tag)].compare_exchange_strong(
                  expected, me)) {
            ++duplicate_attempts;  // tag was already owned => duplicate
          }
          mine.push_back(tag);
        }
        if (!mine.empty() && (rounds % 3U == 0U)) {
          int back = mine.back();
          mine.pop_back();
          unsigned expected = me;
          TF_CHECK(owner[static_cast<unsigned>(back)].compare_exchange_strong(
              expected, 0U));
          q.put(back);
        }
        ++rounds;
        ++total_ops;
        if (rounds >= kRounds) break;
      }
      for (int tag : mine) {
        unsigned expected = me;
        TF_CHECK(owner[static_cast<unsigned>(tag)].compare_exchange_strong(
            expected, 0U));
        q.put(tag);
      }
    });
  }
  for (auto& t : workers) t.join();
  stop.store(true);
  TF_CHECK(duplicate_attempts.load() == 0U);
  TF_CHECK(q.allocated_count() == 0U);
  TF_CHECK(total_ops.load() > 0U);
}

TF_TEST(sbitmap_blocking_and_wake_batch) {
  constexpr unsigned kTags = 32U;
  constexpr unsigned kSleepers = 24U;
  constexpr unsigned kBatch = 8U;
  // Single wait queue so wake_batch is deterministic.
  SbitmapQueue q({kTags, 0U, kBatch, HintPolicy::kRandom,
                  /*nr_wait_queues=*/1U});

  std::vector<int> held;
  for (unsigned i = 0; i < kTags; ++i) {
    held.push_back(q.try_allocate(i % kSleepers));
  }
  TF_REQUIRE(held.size() == kTags);

  std::atomic<unsigned> succeeded{0};
  std::atomic<unsigned> started{0};
  std::vector<std::thread> sleepers;
  for (unsigned i = 0; i < kSleepers; ++i) {
    sleepers.emplace_back([&, i] {
      ++started;
      int tag = q.allocate(i, false, false, /*timeout_ms=*/5000);
      if (tag != SbitmapQueue::kNoTag) {
        ++succeeded;
        q.put(tag);  // hand it back so later sleepers can also progress
      }
    });
  }
  while (started.load() < kSleepers) std::this_thread::yield();
  std::this_thread::sleep_for(30ms);
  TF_CHECK(q.sleeping_waiters() == kSleepers);

  // Fewer than wake_batch frees must wake nobody.
  for (unsigned i = 0; i < kBatch - 1U; ++i) {
    q.put(held.back());
    held.pop_back();
  }
  std::this_thread::sleep_for(30ms);
  TF_CHECK(succeeded.load() == 0U);
  TF_CHECK(q.sleeping_waiters() == kSleepers);

  // One more free reaches the watermark: exactly one waiter wakes.
  q.put(held.back());
  held.pop_back();
  std::this_thread::sleep_for(40ms);
  TF_CHECK(succeeded.load() == 1U);

  // Release the rest; every sleeper must eventually be served (no lost
  // wakeup), but never more than one is woken per watermark batch.
  while (!held.empty()) {
    q.put(held.back());
    held.pop_back();
  }
  for (auto& t : sleepers) t.join();
  TF_CHECK(succeeded.load() == kSleepers);
  TF_CHECK(q.allocated_count() == 0U);
}

TF_TEST(sbitmap_allocate_timeout) {
  SbitmapQueue q({4U, 0U, 8U, HintPolicy::kRandom, 1U});
  std::vector<int> held;
  for (int i = 0; i < 4; ++i) held.push_back(q.try_allocate(0U));
  auto begin = std::chrono::steady_clock::now();
  int tag = q.allocate(0U, false, false, /*timeout_ms=*/50);
  auto elapsed = std::chrono::steady_clock::now() - begin;
  TF_CHECK(tag == SbitmapQueue::kNoTag);
  TF_CHECK(elapsed >= 40ms);
  for (int t : held) q.put(t);
}
