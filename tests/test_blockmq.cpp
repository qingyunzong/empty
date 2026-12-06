#include <atomic>
#include <algorithm>
#include <chrono>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "blkmq/blockmq.hpp"
#include "test_framework.hpp"

using namespace blkmq;
using namespace std::chrono_literals;

TF_TEST(blockmq_requeue_keeps_tag_and_redelivers) {
  BlockMQ mq(BlkMqConfig{8U, 2U, /*depth=*/32U, /*reserved=*/4U,
                         /*shallow=*/28U, /*wake=*/4U});
  Request* r = mq.submit_new(/*cpu=*/0U, Op::kRead, /*sector=*/0U,
                             /*len=*/4U, /*seg=*/1U);
  TF_REQUIRE(r != nullptr);
  const int tag = r->tag;

  auto dispatched = mq.dispatch(0U);
  TF_REQUIRE(dispatched.size() == 1U);
  Request* d = dispatched[0];
  TF_CHECK(d->state == ReqState::kDispatched);

  // Device busy: same tag must be preserved on the requeue path.
  mq.requeue(d);
  TF_CHECK(d->tag == tag);
  TF_CHECK(d->state == ReqState::kRequeued);
  TF_CHECK(mq.dispatch_depth(0U) == 1U);
  TF_CHECK(mq.tags().allocated_count() == 1U);

  auto redispatched = mq.dispatch(0U);
  TF_REQUIRE(redispatched.size() == 1U && redispatched[0] == d);
  mq.complete(d);
  TF_CHECK(d->tag == -1);
  TF_CHECK(mq.tags().allocated_count() == 0U);
}

TF_TEST(blockmq_completion_releases_tag) {
  BlockMQ mq(BlkMqConfig{4U, 2U, 16U, 0U, 16U, 4U});
  std::vector<Request*> reqs;
  for (unsigned i = 0; i < 16U; ++i) {
    Request* r = mq.submit_new(i % 4U, Op::kWrite, i * 8U, 4U, 1U,
                               /*async=*/false, /*reserved=*/false);
    TF_REQUIRE(r != nullptr);
    reqs.push_back(r);
  }
  TF_CHECK(mq.alloc_tag(0U) == SbitmapQueue::kNoTag);  // fully consumed
  for (unsigned h = 0; h < mq.nr_hctx(); ++h) {
    for (Request* d : mq.dispatch(h)) mq.complete(d);
  }
  TF_CHECK(mq.tags().allocated_count() == 0U);
  TF_CHECK(mq.alloc_tag(0U) != SbitmapQueue::kNoTag);
}

TF_TEST(blockmq_e2e_8thread_no_duplicate_tags) {
  constexpr unsigned kDepth = 128U;
  constexpr unsigned kThreads = 8U;
  constexpr unsigned kOpsPerThread = 20000U;
  BlockMQ mq(BlkMqConfig{kThreads, /*hctx=*/4U, kDepth, /*reserved=*/16U,
                         /*shallow=*/96U, /*wake=*/8U});

  // owner[tag] = tid+1 while the tag is held by an in-flight request.  It is
  // set immediately after allocation and cleared inside the tag-freed hook,
  // which runs strictly before the sbitmap makes the tag re-allocatable, so
  // a recycled tag can never observe a stale owner.
  std::vector<std::atomic<unsigned>> owner(kDepth);
  for (auto& a : owner) a.store(0U);
  std::atomic<unsigned long long> duplicates{0};
  std::atomic<unsigned long long> completed{0};
  std::atomic<unsigned long long> requeued{0};
  std::atomic<unsigned long long> merged{0};
  std::atomic<bool> stop{false};
  mq.set_tag_freed_hook([&](int freed_tag) {
    const unsigned idx = static_cast<unsigned>(freed_tag);
    owner[idx].store(0U, std::memory_order_release);
  });

  // One driver thread owns every hctx (each hctx is independently locked),
  // so no request can be completed or requeued twice.
  std::thread driver([&] {
    std::mt19937 rng(7U);
    unsigned consecutive_busy = 0U;
    while (!stop.load(std::memory_order_relaxed)) {
      bool did_work = false;
      for (unsigned hctx = 0; hctx < mq.nr_hctx(); ++hctx) {
        for (Request* r : mq.dispatch(hctx, 16U)) {
          did_work = true;
          if ((rng() & 7U) == 0U) {  // ~12% BLK_STS_RESOURCE busy
            mq.requeue(r);
            ++requeued;
            ++consecutive_busy;
          } else {
            mq.complete(r);
            ++completed;
            consecutive_busy = 0U;
          }
        }
      }
      if (consecutive_busy >= 8U) {
        std::this_thread::sleep_for(1ms);  // let parked requests settle
        consecutive_busy = 0U;
      }
      if (!did_work) std::this_thread::yield();
    }
    // Final drain: sweep every hctx until a full pass moves nothing.  Requeued
    // requests keep their tag and are served from the dispatch head first.
    bool moved = true;
    while (moved) {
      moved = false;
      for (unsigned hctx = 0; hctx < mq.nr_hctx(); ++hctx) {
        for (;;) {
          std::vector<Request*> batch = mq.dispatch(hctx, 32U);
          if (batch.empty()) break;
          moved = true;
          for (Request* r : batch) {
            mq.complete(r);
            ++completed;
          }
        }
      }
    }
  });

  std::vector<std::thread> producers;
  for (unsigned tid = 0; tid < kThreads; ++tid) {
    producers.emplace_back([&, tid] {
      std::mt19937 rng(tid + 99U);
      unsigned ops = 0U;
      while (ops < kOpsPerThread) {
        const bool async_write = (rng() % 4U) != 0U;  // 75% writes
        const Op op = async_write ? Op::kWrite : Op::kRead;
        const std::uint64_t sector = (rng() % 512U) * 4U;
        const int tag =
            mq.alloc_tag(tid, async_write, /*reserved=*/false);
        if (tag == SbitmapQueue::kNoTag) {
          std::this_thread::yield();
          continue;
        }
        TF_REQUIRE(static_cast<unsigned>(tag) < kDepth);
        const unsigned idx = static_cast<unsigned>(tag);
        unsigned expected_owner = 0U;
        if (!owner[idx].compare_exchange_strong(expected_owner,
                                                 tid + 1U)) {
          ++duplicates;  // tag was still owned => double allocation
        }
        std::vector<Request*> absorbed;
        Request* r = mq.submit_tagged(tag, tid, op, sector,
                                      /*nr_sectors=*/4U, /*segments=*/1U,
                                      &absorbed);
        if (r == nullptr) {
          // Overlapping bio rejected: tag/slot already retired by the engine.
          ++ops;
          continue;
        }
        if (std::find(absorbed.begin(), absorbed.end(), r) !=
            absorbed.end()) {
          ++merged;
        }
        ++ops;
      }
    });
  }
  for (auto& t : producers) t.join();
  stop.store(true);
  driver.join();

  for (unsigned h = 0; h < mq.nr_hctx(); ++h) {
    TF_CHECK(mq.elevator_depth(h) == 0U);
    TF_CHECK(mq.dispatch_depth(h) == 0U);
    TF_CHECK(mq.in_flight(h) == 0U);
  }

  TF_CHECK(duplicates.load() == 0U);            // zero duplicate allocation
  TF_CHECK(requeued.load() > 0U);               // busy path exercised
  TF_CHECK(completed.load() > 0U);
  TF_CHECK(merged.load() > 0U);                 // elevator merges happened
  TF_CHECK(mq.tags().allocated_count() == 0U);  // every tag returned
  for (const auto& slot : owner) TF_CHECK(slot.load() == 0U);
  TF_CHECK(mq.free_request_count() == kDepth);  // all request slots returned
}

TF_TEST(blockmq_shallow_protects_sync_readers) {
  constexpr unsigned kDepth = 64U;
  constexpr unsigned kShallow = 24U;
  constexpr unsigned kReserved = 8U;
  BlockMQ mq(BlkMqConfig{8U, 4U, kDepth, kReserved, kShallow, 8U});

  // Flood async (shallow) writers: they must never exceed shallow depth.
  std::set<int> write_tags;
  while (true) {
    int tag = mq.alloc_tag(/*cpu=*/0U, /*async_write=*/true,
                           /*reserved=*/false);
    if (tag == SbitmapQueue::kNoTag) break;
    TF_REQUIRE(write_tags.insert(tag).second);
  }
  TF_CHECK(write_tags.size() == kShallow);

  // Sync readers still get the full normal headroom plus reserved segment.
  unsigned readers = 0U;
  while (true) {
    int tag = mq.alloc_tag(readers % 8U, /*async_write=*/false,
                           /*reserved=*/false);
    if (tag == SbitmapQueue::kNoTag) break;
    ++readers;
  }
  unsigned reserved_readers = 0U;
  while (true) {
    int tag = mq.alloc_tag(reserved_readers % 8U, false, true);
    if (tag == SbitmapQueue::kNoTag) break;
    ++reserved_readers;
  }
  // Normal pool is 56 deep; writers hold 24 shallow tags, so full-depth
  // (sync) allocation reaches the remaining 32 normal tags.
  TF_CHECK(readers == (kDepth - kReserved) - kShallow);
  TF_CHECK(reserved_readers == kReserved);
  TF_CHECK(write_tags.size() + readers + reserved_readers == kDepth);
}

TF_TEST(blockmq_hotplug_preserves_inflight) {
  BlockMQ mq(BlkMqConfig{8U, 4U, 64U, 8U, 48U, 8U});
  Request* r = mq.submit_new(3U, Op::kRead, 0U, 4U, 1U);
  TF_REQUIRE(r != nullptr);
  const unsigned old_hctx = r->hctx;
  auto dispatched = mq.dispatch(old_hctx);
  TF_REQUIRE(dispatched.size() == 1U);

  // Re-map CPUs while the request is in flight; old hctx storage survives.
  mq.remap(2U);
  TF_CHECK(mq.nr_hctx() == 2U);
  TF_CHECK(mq.in_flight(old_hctx) == 1U);
  mq.complete(dispatched[0]);
  TF_CHECK(mq.tags().allocated_count() == 0U);

  // New submissions follow the new mapping.
  Request* r2 = mq.submit_new(3U, Op::kWrite, 8U, 4U, 1U);
  TF_REQUIRE(r2 != nullptr);
  TF_CHECK(r2->hctx == 3U % 2U);
}
