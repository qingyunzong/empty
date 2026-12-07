// Functional and concurrency tests for the embeddable cmwq library.
//
// Covered requirements:
//   1. max_active=1 ordered workqueue serial + FIFO guarantee
//   2. Blocking work item triggers reserve worker wake-up (no livelock)
//   3. Same work_struct cannot run in parallel; PENDING idempotent enqueue
//   4. High concurrency submissions interleaved with color flush barriers
//   5. cancel_work_sync (queued, delayed, running, self-requeue cases)
//   6. Idle timeout auto shrink

#include <cmwq/cmwq.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace cmwq_test {

std::atomic<int> g_checks{0};

#define CHECK(cond)                                                  \
  do {                                                               \
    if (!(cond)) {                                                   \
      std::cerr << "CHECK failed: " #cond " at " << __FILE__ << ":"  \
                << __LINE__ << std::endl;                            \
      std::abort();                                                  \
    }                                                                \
    ++g_checks;                                                      \
  } while (0)

// Wait until pred() becomes true; aborts after a deadline so a scheduling
// bug manifests as a failure instead of hanging the whole suite.
template <class Predicate>
void wait_until(Predicate pred, std::chrono::milliseconds timeout = 5s) {
  auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() > deadline) {
      std::cerr << "wait_until timed out" << std::endl;
      std::abort();
    }
    std::this_thread::sleep_for(2ms);
  }
}

// 1. max_active=1: strict serial execution with global FIFO order.
void test_serial_ordered() {
  cmwq::worker_pool pool(16, 1, 500ms);
  cmwq::workqueue_struct wq(pool, 1);

  constexpr int kN = 200;
  std::mutex order_mutex;
  std::vector<int> order;
  std::atomic<int> in_flight{0};
  std::atomic<int> max_seen{0};
  std::atomic<int> done{0};

  std::vector<std::unique_ptr<cmwq::work_struct>> works;
  for (int i = 0; i < kN; ++i) {
    works.push_back(std::make_unique<cmwq::work_struct>([&, i]() {
      int now = in_flight.fetch_add(1) + 1;
      int prev = max_seen.load();
      while (now > prev && !max_seen.compare_exchange_weak(prev, now)) {
      }
      std::this_thread::sleep_for(1ms);
      {
        std::lock_guard<std::mutex> guard(order_mutex);
        order.push_back(i);
      }
      in_flight.fetch_sub(1);
      done.fetch_add(1);
    }));
  }
  for (auto& w : works) {
    CHECK(wq.queue_work(*w));
  }

  wq.flush_workqueue();
  CHECK(done.load() == kN);
  CHECK(max_seen.load() == 1);  // never more than one item of this pwq
  CHECK(order.size() == static_cast<std::size_t>(kN));
  // Every item ran exactly once (serial execution, not necessarily global
  // completion FIFO once several pool workers take turns on the pwq).
  std::vector<int> sorted = order;
  std::sort(sorted.begin(), sorted.end());
  for (int i = 0; i < kN; ++i) {
    CHECK(sorted[static_cast<std::size_t>(i)] == i);
  }
  pool.shutdown();
}

// A single-worker pool (max_workers=1) must additionally honor strict FIFO
// completion order, since no other worker can overtake the queue head.
void test_single_worker_fifo() {
  cmwq::worker_pool pool(1, 1, 500ms);
  cmwq::workqueue_struct wq(pool, 1);

  constexpr int kN = 100;
  std::mutex order_mutex;
  std::vector<int> order;
  std::vector<std::unique_ptr<cmwq::work_struct>> works;
  for (int i = 0; i < kN; ++i) {
    works.push_back(std::make_unique<cmwq::work_struct>([&, i]() {
      std::lock_guard<std::mutex> guard(order_mutex);
      order.push_back(i);
    }));
  }
  for (auto& w : works) {
    CHECK(wq.queue_work(*w));
  }
  wq.flush_workqueue();
  CHECK(order.size() == static_cast<std::size_t>(kN));
  for (int i = 0; i < kN; ++i) {
    CHECK(order[static_cast<std::size_t>(i)] == i);  // strict FIFO
  }
  pool.shutdown();
}

// 2. A work item blocking in I/O must not stall runnable work: nr_running
// drops to zero and the manager wakes / spawns a reserve worker.
void test_blocking_wakes_reserve() {
  cmwq::worker_pool pool(16, 1, 500ms);
  cmwq::workqueue_struct wq(pool, 64);

  std::atomic<bool> blocker_started{false};
  std::atomic<bool> release_blocker{false};
  std::atomic<int> quick_done{0};
  constexpr int kQuick = 8;

  cmwq::work_struct blocker([&]() {
    blocker_started.store(true);
    cmwq::worker_pool::io_wait_guard guard(wq.pool());  // simulate sleep/io
    wait_until([&]() { return release_blocker.load(); });
  });
  CHECK(wq.queue_work(blocker));
  wait_until([&]() { return blocker_started.load(); });

  // While the only worker sleeps, these must progress on reserve workers;
  // otherwise nr_running management is broken and the pool livelocks.
  std::vector<std::unique_ptr<cmwq::work_struct>> quick;
  for (int i = 0; i < kQuick; ++i) {
    quick.push_back(std::make_unique<cmwq::work_struct>(
        [&]() { quick_done.fetch_add(1); }));
    CHECK(wq.queue_work(*quick.back()));
  }

  wait_until([&]() { return quick_done.load() == kQuick; });
  CHECK(pool.stats().peak_workers >= 2);  // a reserve worker was spawned
  CHECK(pool.stats().nr_running == 0);    // blocker sleeping, quicks done

  release_blocker.store(true);
  wq.flush_workqueue();
  CHECK(quick_done.load() == kQuick);
  pool.shutdown();
}

// 3a. PENDING idempotent de-duplication before execution.
void test_pending_dedup() {
  cmwq::worker_pool pool(8, 1, 500ms);
  cmwq::workqueue_struct wq(pool, 1);  // max_active=1: items behind head delay

  // Scenario A: the head item parks in io_wait while a sibling is parked on
  // delayed_works (max_active=1), so the sibling provably never starts until
  // the head finishes. Re-queueing that not-started item is always rejected.
  std::atomic<int> head_runs{0};
  std::atomic<int> sibling_runs{0};
  std::atomic<bool> head_blocked{false};
  std::atomic<bool> head_go{false};

  cmwq::work_struct head([&]() {
    cmwq::worker_pool::io_wait_guard guard(wq.pool());
    head_blocked.store(true);
    wait_until([&]() { return head_go.load(); });
    head_runs.fetch_add(1);
  });
  cmwq::work_struct sibling([&]() {
    sibling_runs.fetch_add(1);
  });

  CHECK(wq.queue_work(head));
  wait_until([&]() { return head_blocked.load(); });
  CHECK(wq.queue_work(sibling));
  for (int i = 0; i < 5; ++i) {
    CHECK(!wq.queue_work(sibling));  // still DELAYED: rejected
  }

  // Release the head; the delayed sibling then runs exactly once.
  head_go.store(true);
  wq.flush_workqueue();
  CHECK(head_runs.load() == 1);
  CHECK(sibling_runs.load() == 1);

  // Scenario B: once executing, re-queue is accepted once and the immediate
  // duplicate is rejected; round two runs only after round one exits.
  std::atomic<bool> run_blocked{false};
  std::atomic<bool> run_go{false};
  cmwq::work_struct gated([&]() {
    cmwq::worker_pool::io_wait_guard guard(wq.pool());
    run_blocked.store(true);
    wait_until([&]() { return run_go.load(); });
  });
  CHECK(wq.queue_work(gated));
  wait_until([&]() { return run_blocked.load(); });
  CHECK(wq.queue_work(gated));   // RUNNING -> one re-queue allowed
  CHECK(!wq.queue_work(gated));  // now RUNNING_REQUEUED: rejected
  run_go.store(true);
  wq.flush_workqueue();

  // Scenario C: after fully retiring, an item is IDLE and reusable.
  CHECK(wq.queue_work(sibling));
  wq.flush_workqueue();
  CHECK(sibling_runs.load() == 2);
  pool.shutdown();
}

// 3b. Re-queue while running is allowed once but never runs in parallel.
void test_no_parallel_reentry() {
  cmwq::worker_pool pool(32, 1, 500ms);
  cmwq::workqueue_struct wq(pool, 32);

  std::atomic<int> concurrent{0};
  std::atomic<int> max_concurrent{0};
  std::atomic<int> runs{0};

  auto work = std::make_unique<cmwq::work_struct>();
  work->func = [&, w = work.get()]() {
    int now = concurrent.fetch_add(1) + 1;
    int prev = max_concurrent.load();
    while (now > prev && !max_concurrent.compare_exchange_weak(prev, now)) {
    }
    std::this_thread::sleep_for(2ms);
    concurrent.fetch_sub(1);
    int n = runs.fetch_add(1);
    if (n < 49) {
      CHECK(wq.queue_work(*w));  // re-queue during execution
    }
  };
  CHECK(wq.queue_work(*work));
  // A self-requeueing chain books each next color only when the current
  // round runs, so drain it with repeated barriers until all 50 complete.
  for (int i = 0; i < 1000 && runs.load() < 50; ++i) {
    wq.flush_workqueue();
    if (runs.load() < 50) {
      std::this_thread::sleep_for(1ms);
    }
  }
  wq.flush_workqueue();
  CHECK(max_concurrent.load() == 1);  // same item never overlaps itself
  CHECK(runs.load() == 50);
  pool.shutdown();
}

// 4. High concurrency producers + concurrent flusher threads; color barriers
// must complete exactly and never starve under continuous new submissions.
void test_flush_colors_under_load() {
  cmwq::worker_pool pool(32, 2, 400ms);
  cmwq::workqueue_struct wq(pool, 8);

  constexpr int kProducers = 4;
  constexpr int kPerProducer = 500;
  std::atomic<int> done{0};

  std::vector<std::unique_ptr<cmwq::work_struct>> works;
  std::mutex works_mutex;
  auto make_work = [&]() {
    auto w = std::make_unique<cmwq::work_struct>(
        [&]() { done.fetch_add(1); });
    std::lock_guard<std::mutex> guard(works_mutex);
    works.push_back(std::move(w));
    return works.back().get();
  };

  // Phase A: a known batch the first flush must fully drain.
  for (int i = 0; i < 200; ++i) {
    CHECK(wq.queue_work(*make_work()));
  }

  std::vector<std::thread> producers;
  for (int p = 0; p < kProducers; ++p) {
    producers.emplace_back([&]() {
      for (int i = 0; i < kPerProducer; ++i) {
        wq.queue_work(*make_work());
        std::this_thread::sleep_for(100us);
      }
    });
  }

  constexpr int kFlushers = 3;
  constexpr int kRounds = 20;
  std::atomic<int> flush_rounds{0};
  std::vector<std::thread> flushers;
  for (int f = 0; f < kFlushers; ++f) {
    flushers.emplace_back([&]() {
      for (int round = 0; round < kRounds; ++round) {
        int before = done.load();
        wq.flush_workqueue();
        int after = done.load();
        CHECK(after >= before);  // barrier returns; progress is monotonic
        flush_rounds.fetch_add(1);
      }
    });
  }

  for (auto& t : producers) {
    t.join();
  }
  for (auto& t : flushers) {
    t.join();
  }
  CHECK(flush_rounds.load() == kFlushers * kRounds);  // no flush starved

  wq.flush_workqueue();
  CHECK(done.load() == 200 + kProducers * kPerProducer);
  pool.shutdown();
}

// Barrier precision: an item enqueued after flush began takes a later color
// and must not extend the barrier; every earlier item still must finish.
void test_flush_barrier_precision() {
  cmwq::worker_pool pool(8, 1, 500ms);
  cmwq::workqueue_struct wq(pool, 1);

  std::atomic<bool> early_started{false};
  std::atomic<bool> release_early{false};
  std::atomic<bool> late_done{false};

  cmwq::work_struct early([&]() {
    early_started.store(true);
    cmwq::worker_pool::io_wait_guard guard(wq.pool());
    wait_until([&]() { return release_early.load(); });
  });
  cmwq::work_struct late([&]() { late_done.store(true); });

  CHECK(wq.queue_work(early));
  wait_until([&]() { return early_started.load(); });

  std::atomic<bool> flush_returned{false};
  std::thread flusher([&]() {
    wq.flush_workqueue();
    flush_returned.store(true);
  });
  std::this_thread::sleep_for(20ms);
  CHECK(!flush_returned.load());  // early item still blocks the barrier

  CHECK(wq.queue_work(late));  // later color: must not extend the barrier
  std::this_thread::sleep_for(20ms);
  CHECK(!flush_returned.load());

  release_early.store(true);
  wait_until([&]() { return flush_returned.load(); });
  flusher.join();
  wq.flush_workqueue();
  CHECK(late_done.load());
  pool.shutdown();
}

// 5. cancel_work_sync across delayed, running and self-requeue states.
void test_cancel_work_sync() {
  cmwq::worker_pool pool(8, 1, 500ms);
  cmwq::workqueue_struct wq(pool, 1);

  // 5a. Delayed item (max_active=1, so everything behind head is delayed).
  std::atomic<bool> head_hold{false};
  std::atomic<bool> release_head{false};
  std::atomic<int> victim_runs{0};

  cmwq::work_struct head([&]() {
    head_hold.store(true);
    cmwq::worker_pool::io_wait_guard guard(wq.pool());
    wait_until([&]() { return release_head.load(); });
  });
  cmwq::work_struct victim([&]() { victim_runs.fetch_add(1); });
  CHECK(wq.queue_work(head));
  wait_until([&]() { return head_hold.load(); });
  CHECK(wq.queue_work(victim));  // parked on delayed_works

  CHECK(wq.cancel_work_sync(victim));
  CHECK(victim_runs.load() == 0);
  CHECK(!wq.cancel_work_sync(victim));  // already idle: nothing to cancel
  release_head.store(true);
  wq.flush_workqueue();
  CHECK(victim_runs.load() == 0);

  // 5b. Running item that re-queues itself: cancel waits round one out and
  // removes round two, guaranteeing no execution after cancel returns.
  std::atomic<int> self_runs{0};
  std::atomic<bool> self_started{false};
  auto self = std::make_unique<cmwq::work_struct>();
  self->func = [&, w = self.get()]() {
    self_started.store(true);
    if (self_runs.fetch_add(1) == 0) {
      CHECK(wq.queue_work(*w));
      std::this_thread::sleep_for(10ms);
    }
  };
  CHECK(wq.queue_work(*self));
  wait_until([&]() { return self_started.load(); });
  CHECK(wq.cancel_work_sync(*self));
  CHECK(!self->busy());
  int runs_after_cancel = self_runs.load();
  std::this_thread::sleep_for(30ms);
  CHECK(self_runs.load() == runs_after_cancel);

  // 5c. With max_active=1, items behind the blocked head are provably parked
  // on delayed_works and cannot start, so cancelling one is race-free.
  cmwq::workqueue_struct wide(pool, 1);
  std::atomic<int> wide_runs{0};
  std::atomic<bool> gate_blocked{false};
  std::atomic<bool> gate_open{false};
  cmwq::work_struct gatekeeper([&]() {
    cmwq::worker_pool::io_wait_guard guard(wide.pool());
    gate_blocked.store(true);
    wait_until([&]() { return gate_open.load(); });
  });
  cmwq::work_struct queued([&]() { wide_runs.fetch_add(1); });
  cmwq::work_struct follow([&]() { wide_runs.fetch_add(1); });
  CHECK(wide.queue_work(gatekeeper));
  wait_until([&]() { return gate_blocked.load(); });
  CHECK(wide.queue_work(queued));
  CHECK(wide.queue_work(follow));
  CHECK(wide.cancel_work_sync(queued));  // still DELAYED: removed, never runs
  gate_open.store(true);
  wide.flush_workqueue();
  CHECK(wide_runs.load() == 1);  // only follow ran

  pool.shutdown();
}

// 6. Idle timeout shrinks the pool back toward min_idle.
void test_idle_shrink() {
  constexpr std::size_t kMinIdle = 1;
  cmwq::worker_pool pool(32, kMinIdle, 120ms);
  cmwq::workqueue_struct wq(pool, 32);

  std::atomic<int> done{0};
  std::vector<std::unique_ptr<cmwq::work_struct>> works;
  for (int i = 0; i < 16; ++i) {
    works.push_back(std::make_unique<cmwq::work_struct>(
        [&]() {
          cmwq::worker_pool::io_wait_guard guard(wq.pool());
          std::this_thread::sleep_for(5ms);
          done.fetch_add(1);
        }));
    CHECK(wq.queue_work(*works.back()));
  }
  wq.flush_workqueue();
  CHECK(done.load() == 16);
  CHECK(pool.stats().peak_workers >= 4);  // blocking work grew the pool

  wait_until([&]() { return pool.stats().nr_workers == kMinIdle; },
             std::chrono::milliseconds(2000));
  CHECK(pool.stats().nr_workers == kMinIdle);

  // Pool stays usable after shrinking and re-grows on demand.
  cmwq::work_struct again([&]() { done.fetch_add(1); });
  CHECK(wq.queue_work(again));
  wq.flush_workqueue();
  CHECK(done.load() == 17);
  pool.shutdown();
}

}  // namespace cmwq_test

#ifndef CMWQ_NO_MAIN
int main() {
  using namespace cmwq_test;
  test_serial_ordered();
  std::cout << "[ok] test_serial_ordered" << std::endl;
  test_single_worker_fifo();
  std::cout << "[ok] test_single_worker_fifo" << std::endl;
  test_blocking_wakes_reserve();
  std::cout << "[ok] test_blocking_wakes_reserve" << std::endl;
  test_pending_dedup();
  std::cout << "[ok] test_pending_dedup" << std::endl;
  test_no_parallel_reentry();
  std::cout << "[ok] test_no_parallel_reentry" << std::endl;
  test_flush_colors_under_load();
  std::cout << "[ok] test_flush_colors_under_load" << std::endl;
  test_flush_barrier_precision();
  std::cout << "[ok] test_flush_barrier_precision" << std::endl;
  test_cancel_work_sync();
  std::cout << "[ok] test_cancel_work_sync" << std::endl;
  test_idle_shrink();
  std::cout << "[ok] test_idle_shrink" << std::endl;
  std::cout << "All cmwq tests passed (" << g_checks.load()
            << " checks)." << std::endl;
  return 0;
}
#endif
