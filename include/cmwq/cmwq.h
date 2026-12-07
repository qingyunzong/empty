// cmwq.h - Embeddable Concurrency Managed Workqueue (Linux CMWQ semantics, C++17)
//
// Header-only, pure standard library. Mirrors the kernel's per-CPU
// worker_pool / pool_workqueue machinery:
//
//   * Several logical workqueues (workqueue_struct) share one worker_pool.
//   * Each logical queue is rate limited through pool_workqueue::max_active;
//     over-limit items park on pool_workqueue::delayed_works and are activated
//     in FIFO order as running items finish.
//   * work_struct carries a PENDING style state: re-queueing an item that has
//     not started running returns false; a running item may be re-queued once
//     but the same item can never execute concurrently in the pool.
//   * The pool tracks nr_running (non-sleeping workers). Block hooks
//     (block_begin/block_end or io_wait_guard) decrement it so a blocked item
//     lets a reserve worker wake up (or be spawned by the in-pool manager
//     logic) instead of livelocking the CPU; waking restores the count so
//     concurrency stays managed.
//   * Idle workers above min_idle expire on idle_timeout and the pool shrinks.
//   * flush_workqueue implements multi color generation barriers immune to
//     starvation from continuous new submissions.
//   * cancel_work_sync removes a queued item or waits for a running item to
//     finish (including cancelling a re-queue made while running).
//
// All shared state is protected by worker_pool::mutex_; two condition
// variables separate worker scheduling from external completion waiters.
#ifndef CMWQ_CMWQ_H_
#define CMWQ_CMWQ_H_

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace cmwq {

// Intrusive doubly linked list node, mirroring kernel struct list_head.
// owner avoids any offsetof/reinterpret_cast when walking a list.
struct ListNode {
  ListNode* next{this};
  ListNode* prev{this};
  void* owner{nullptr};

  bool empty() const { return next == this; }
};

inline void list_init(ListNode& node) {
  node.next = &node;
  node.prev = &node;
  node.owner = nullptr;
}

// Insert node at the tail of the list headed by head.
inline void list_insert_tail(ListNode& head, ListNode& node, void* owner) {
  node.owner = owner;
  node.prev = head.prev;
  node.next = &head;
  head.prev->next = &node;
  head.prev = &node;
}

// Remove node from whatever list it currently belongs to.
inline void list_remove(ListNode& node) {
  node.prev->next = node.next;
  node.next->prev = node.prev;
  list_init(node);
}

class workqueue_struct;
class worker_pool;
struct pool_workqueue;

// Mirror of kernel work_struct. Embed in user objects or allocate directly.
class work_struct {
 public:
  work_struct() = default;
  explicit work_struct(std::function<void()> fn) : func(std::move(fn)) {}

  // PENDING style lifecycle. RUNNING* means the item is currently executing;
  // the kernel likewise clears PENDING before invoking the work function.
  enum class state : std::uint8_t {
    IDLE,             // not queued, not running (may be (re)queued)
    QUEUED,           // sitting on the shared worker_pool runnable list
    DELAYED,          // parked on pool_workqueue::delayed_works
    RUNNING,          // executing; another queue attempt fails until finish
    RUNNING_REQUEUED  // executing and already re-queued for a second round
  };

  std::function<void()> func;
  ListNode node;
  state st{state::IDLE};
  pool_workqueue* pwq{nullptr};
  std::uint64_t color{0};  // color generation assigned at queue time
  std::uint64_t prev_color{0};  // round-one color while RUNNING_REQUEUED
  std::uint64_t seq{0};  // per-pwq enqueue order assigned at queue time

  bool busy() const { return st != state::IDLE; }
  bool executing() const {
    return st == state::RUNNING || st == state::RUNNING_REQUEUED;
  }
};

struct pool_workqueue {
  workqueue_struct* wq{nullptr};
  worker_pool* pool{nullptr};
  std::size_t max_active{1};
  std::size_t nr_active{0};  // active (non-delayed) items of this pwq

  ListNode delayed_works;  // work_struct::node entries in DELAYED state

  // Color bookkeeping (kernel: work_color / flush_color / nr_in_flight).
  std::uint64_t work_color{0};   // color given to the next queue_work
  std::uint64_t flush_color{0};  // lowest undrained color generation
  std::uint64_t next_seq{0};     // seq of the next item this pwq may dispatch
  std::uint64_t seq_tail{0};     // one past the last assigned enqueue seq
  std::map<std::uint64_t, std::size_t> inflight;  // color -> item count

  pool_workqueue() { list_init(delayed_works); }
};

struct Worker {
  std::thread::id id;
  bool idle{true};
  bool sleeping{false};  // true while blocked inside a work function
};

// Thread-local worker context; only meaningful on pool worker threads.
// Set by worker_loop, consumed by the block_begin/block_end nr_running hooks.
struct worker_context {
  worker_pool* pool{nullptr};
  Worker* self{nullptr};
};
inline thread_local worker_context current_worker;

struct pool_stats {
  std::size_t nr_workers{0};
  std::size_t nr_idle{0};
  std::size_t nr_running{0};  // non-sleeping executing workers
  std::size_t peak_workers{0};
  std::size_t total_spawned{0};
  bool stopping{false};
};

class worker_pool {
 public:
  static constexpr std::size_t kDefaultMaxWorkers = 256;
  static constexpr std::size_t kDefaultMinIdle = 1;

  explicit worker_pool(
      std::size_t max_workers = kDefaultMaxWorkers,
      std::size_t min_idle = kDefaultMinIdle,
      std::chrono::milliseconds idle_timeout = std::chrono::milliseconds(2000))
      : max_workers_(max_workers),
        min_idle_(min_idle),
        idle_timeout_(idle_timeout) {
    list_init(work_list_);
  }

  worker_pool(const worker_pool&) = delete;
  worker_pool& operator=(const worker_pool&) = delete;

  ~worker_pool() { shutdown(); }

  // Stop accepting work and join every worker. Items still queued at shutdown
  // are abandoned (mirrors destroy_workqueue after the caller flushed).
  void shutdown() {
    {
      std::lock_guard<std::mutex> guard(mutex_);
      if (stopping_) {
        return;
      }
      stopping_ = true;
    }
    worker_cv_.notify_all();
    completion_cv_.notify_all();
    std::vector<std::thread> threads;
    {
      std::lock_guard<std::mutex> guard(mutex_);
      threads.swap(threads_);
    }
    for (std::thread& t : threads) {
      if (t.joinable()) {
        t.join();
      }
    }
  }

  pool_stats stats() const {
    std::lock_guard<std::mutex> guard(mutex_);
    pool_stats s;
    s.nr_workers = workers_.size();
    s.nr_idle = nr_idle_;
    s.nr_running = nr_running_;
    s.peak_workers = peak_workers_;
    s.total_spawned = total_spawned_;
    s.stopping = stopping_;
    return s;
  }

  // nr_running hook: invoke (or use io_wait_guard) when the current work item
  // is about to sleep / wait on I/O. Decrements nr_running and, while runnable
  // work exists with nobody running, wakes an idle worker or has the manager
  // logic spawn a new one, preventing same-CPU livelock.
  void block_begin() {
    worker_context* ctx = &current_worker;
    if (ctx->pool != this || ctx->self == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> guard(mutex_);
    if (stopping_ || ctx->self->sleeping) {
      return;
    }
    ctx->self->sleeping = true;
    if (nr_running_ > 0) {
      --nr_running_;
    }
    wake_or_spawn_locked();
  }

  // nr_running hook: invoke when the item wakes up. Restores nr_running so
  // concurrency stays managed (each worker still runs one item at a time).
  void block_end() {
    worker_context* ctx = &current_worker;
    if (ctx->pool != this || ctx->self == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> guard(mutex_);
    if (!ctx->self->sleeping) {
      return;
    }
    ctx->self->sleeping = false;
    ++nr_running_;
  }

  // RAII companion for block_begin/block_end.
  class io_wait_guard {
   public:
    explicit io_wait_guard(worker_pool& pool) : pool_(pool) {
      pool_.block_begin();
    }
    ~io_wait_guard() { pool_.block_end(); }
    io_wait_guard(const io_wait_guard&) = delete;
    io_wait_guard& operator=(const io_wait_guard&) = delete;

   private:
    worker_pool& pool_;
  };

 private:
  friend class workqueue_struct;

  mutable std::mutex mutex_;
  std::condition_variable worker_cv_;      // worker scheduling
  std::condition_variable completion_cv_;  // flush / cancel waiters

  std::vector<std::thread> threads_;
  std::map<std::thread::id, Worker> workers_;

  ListNode work_list_;  // shared runnable list (all pwqs), work_struct::node

  std::size_t nr_workers_total_{0};
  std::size_t nr_idle_{0};
  std::size_t nr_running_{0};
  std::size_t peak_workers_{0};
  std::size_t total_spawned_{0};
  std::size_t max_workers_;
  std::size_t min_idle_;
  std::chrono::milliseconds idle_timeout_;
  bool stopping_{false};

  // ---- helpers, all called with mutex_ held ----

  static work_struct* as_work(ListNode* node) {
    return static_cast<work_struct*>(node->owner);
  }

  bool has_runnable_locked() const {
    for (ListNode* cur = work_list_.next; cur != &work_list_;
         cur = cur->next) {
      work_struct* work = as_work(cur);
      if (!work->executing() && work->pwq != nullptr &&
          work->seq == work->pwq->next_seq) {
        return true;
      }
    }
    return false;
  }

  // First runnable item whose per-pwq order ticket is due. Enforcing
  // pwq->next_seq here keeps each logical queue strictly FIFO even when the
  // shared pool list interleaves several pwqs or delayed activations.
  // Running-requeued items stay linked but are skipped (no parallel re-entry).
  work_struct* first_runnable_locked() const {
    for (ListNode* cur = work_list_.next; cur != &work_list_;
         cur = cur->next) {
      work_struct* work = as_work(cur);
      if (!work->executing() && work->pwq != nullptr &&
          work->seq == work->pwq->next_seq) {
        return work;
      }
    }
    return nullptr;
  }

  // Recompute a pwq's dispatch frontier from its live items. The next
  // dispatchable seq is the smallest seq currently present (active or
  // delayed); if the pwq is empty, the frontier simply catches up to the
  // allocation tail. This naturally skips seqs whose items were cancelled
  // before they ever ran, so surviving items never wait on a dead ticket.
  void advance_seq_locked(pool_workqueue& pwq) {
    bool found = false;
    std::uint64_t smallest = pwq.seq_tail;
    auto consider = [&](std::uint64_t seq) {
      if (!found || seq < smallest) {
        smallest = seq;
        found = true;
      }
    };
    for (ListNode* cur = work_list_.next; cur != &work_list_;
         cur = cur->next) {
      work_struct* w = as_work(cur);
      if (w->pwq == &pwq) {
        consider(w->seq);
      }
    }
    for (ListNode* cur = pwq.delayed_works.next; cur != &pwq.delayed_works;
         cur = cur->next) {
      consider(as_work(cur)->seq);
    }
    pwq.next_seq = found ? smallest : pwq.seq_tail;
  }

  // Kernel manager rule: pending work with no non-sleeping running worker.
  bool need_more_worker_locked() const {
    return nr_running_ == 0 && has_runnable_locked();
  }

  void wake_or_spawn_locked() {
    if (!need_more_worker_locked()) {
      return;
    }
    if (nr_idle_ > 0) {
      worker_cv_.notify_one();
    } else if (workers_.size() < max_workers_) {
      spawn_worker_locked();
    }
  }

  void spawn_worker_locked() {
    std::size_t index = nr_workers_total_;
    ++nr_workers_total_;
    ++total_spawned_;
    threads_.emplace_back([this, index]() { worker_loop(index); });
  }

  void register_worker_locked(std::size_t index) {
    std::thread::id id = std::this_thread::get_id();
    Worker w;
    w.id = id;
    workers_.emplace(id, std::move(w));
    Worker* self = &workers_.find(id)->second;
    ++nr_idle_;
    if (workers_.size() > peak_workers_) {
      peak_workers_ = workers_.size();
    }
    current_worker.pool = this;
    current_worker.self = self;
    (void)index;
  }

  void unregister_worker_locked() {
    Worker* self = current_worker.self;
    if (self != nullptr) {
      if (self->idle && nr_idle_ > 0) {
        --nr_idle_;
      }
      if (self->sleeping && nr_running_ > 0) {
        --nr_running_;
      }
      workers_.erase(self->id);
    }
    current_worker.pool = nullptr;
    current_worker.self = nullptr;
  }

  // Record one active item of color c for pwq.
  void add_inflight_locked(pool_workqueue& pwq, std::uint64_t color) {
    ++pwq.inflight[color];
  }

  // Item of color c finished / was cancelled: drop bookkeeping and advance
  // the flush frontier once a whole color generation drains.
  void dec_inflight_locked(pool_workqueue& pwq, std::uint64_t color) {
    auto it = pwq.inflight.find(color);
    if (it == pwq.inflight.end()) {
      return;
    }
    if (it->second > 1) {
      --it->second;
      return;
    }
    pwq.inflight.erase(it);
    if (pwq.flush_color == color) {
      recompute_flush_locked(pwq);
    }
  }

  void recompute_flush_locked(pool_workqueue& pwq) {
    // flush_color is the lowest not-fully-drained generation; it cannot pass
    // work_color (the frontier that new submissions keep moving forward).
    std::uint64_t frontier = pwq.work_color;
    if (!pwq.inflight.empty()) {
      std::uint64_t lowest = pwq.inflight.begin()->first;
      if (lowest < frontier) {
        frontier = lowest;
      }
    }
    pwq.flush_color = frontier;
    completion_cv_.notify_all();
  }

  // Move the head delayed item of pwq back onto the shared active list.
  void activate_one_delayed_locked(pool_workqueue& pwq) {
    if (pwq.delayed_works.empty()) {
      return;
    }
    ListNode* node = pwq.delayed_works.next;
    work_struct* work = as_work(node);
    list_remove(*node);
    work->st = work_struct::state::QUEUED;
    // Append at the tail so the item keeps its original enqueue-time
    // position relative to everything queued while it was delayed.
    list_insert_tail(work_list_, work->node, work);
  }

  // queue_work implementation shared by every workqueue_struct.
  bool queue_work_locked(pool_workqueue& pwq, work_struct& work) {
    if (stopping_ || !work.func) {
      return false;
    }
    // WORK_STRUCT_PENDING semantics.
    if (work.st == work_struct::state::QUEUED ||
        work.st == work_struct::state::DELAYED ||
        work.st == work_struct::state::RUNNING_REQUEUED) {
      return false;  // already pending: idempotent de-duplication
    }
    if (work.executing()) {
      // A running item is bound to its original pool_workqueue; the kernel
      // never migrates busy work, so re-queueing through another logical
      // queue (or pool) is rejected instead of corrupting color accounting.
      if (work.pwq != &pwq) {
        return false;
      }
      // Re-queue allowed once while running; the worker skips it until the
      // current invocation ends, so no same-pool parallel re-entry.
      work.st = work_struct::state::RUNNING_REQUEUED;
      work.pwq = &pwq;
      work.prev_color = work.color;  // remember round one to settle later
      work.color = pwq.work_color;
      work.seq = pwq.seq_tail++;  // round two takes the next order ticket
      add_inflight_locked(pwq, pwq.work_color);
      ++pwq.nr_active;
      ++pwq.work_color;
      // It is already linked on work_list_; just ensure a manager is aware.
      wake_or_spawn_locked();
      return true;
    }

    work.pwq = &pwq;
    work.color = pwq.work_color;
    work.seq = pwq.seq_tail++;
    add_inflight_locked(pwq, pwq.work_color);
    ++pwq.work_color;

    if (pwq.nr_active >= pwq.max_active) {
      // Over the per-pwq concurrency limit: park on delayed_works.
      work.st = work_struct::state::DELAYED;
      list_insert_tail(pwq.delayed_works, work.node, &work);
      return true;
    }

    ++pwq.nr_active;
    work.st = work_struct::state::QUEUED;
    list_insert_tail(work_list_, work.node, &work);
    wake_or_spawn_locked();
    return true;
  }

  // Tear down an item that left either list via completion or cancellation.
  void finish_work_locked(work_struct& work) {
    pool_workqueue* pwq = work.pwq;
    if (pwq != nullptr) {
      dec_inflight_locked(*pwq, work.color);
      if (pwq->nr_active > 0) {
        --pwq->nr_active;
      }
      if (work.st != work_struct::state::RUNNING_REQUEUED) {
        activate_one_delayed_locked(*pwq);
        advance_seq_locked(*pwq);
      }
    }
    work.st = work_struct::state::IDLE;
    work.pwq = nullptr;
    list_init(work.node);
  }

  // cancel_work_sync: remove a queued/delayed item or wait for a running one.
  bool cancel_work_sync_locked(std::unique_lock<std::mutex>& lock,
                               work_struct& work) {
    if (work.st == work_struct::state::IDLE) {
      return false;
    }
    if (work.executing()) {
      // Running: invalidate any re-queue and wait for this invocation (and
      // any bookkeeping it already produced) to fully retire.
      bool requeued = work.st == work_struct::state::RUNNING_REQUEUED;
      pool_workqueue* pwq = work.pwq;
      std::uint64_t color = work.color;
      // The worker may pick up round two (re-queue) before/while we wait,
      // cycling RUNNING_REQUEUED -> QUEUED -> RUNNING. Loop until the item
      // is no longer executing; every completed round settles its own color
      // slot through the worker path, so only a still-queued final round
      // needs explicit removal here.
      while (work.executing()) {
        wait_completion_locked(lock,
                               [&work]() { return !work.executing(); });
      }
      if (work.st == work_struct::state::IDLE) {
        return requeued;
      }
      // Retired onto a list (QUEUED/DELAYED) but not yet picked up: cancel
      // that remaining round using its current color bookkeeping.
      list_remove(work.node);
      if (pwq != nullptr) {
        dec_inflight_locked(*pwq, work.color);
        if (pwq->nr_active > 0) {
          --pwq->nr_active;
        }
        activate_one_delayed_locked(*pwq);
        advance_seq_locked(*pwq);
      }
      work.st = work_struct::state::IDLE;
      work.pwq = nullptr;
      list_init(work.node);
      (void)color;
      completion_cv_.notify_all();
      return true;
    }

    pool_workqueue* pwq = work.pwq;
    list_remove(work.node);
    if (pwq != nullptr) {
      dec_inflight_locked(*pwq, work.color);
      if (pwq->nr_active > 0) {
        --pwq->nr_active;
      }
      if (work.st == work_struct::state::DELAYED) {
        // A delayed item never consumed an active slot itself; its removal
        // frees nothing, but a later completion still activates the head.
      }
      activate_one_delayed_locked(*pwq);
      advance_seq_locked(*pwq);
    }
    work.st = work_struct::state::IDLE;
    work.pwq = nullptr;
    list_init(work.node);
    wake_or_spawn_locked();
    completion_cv_.notify_all();
    return true;
  }

  // flush_workqueue: wait until every item of an earlier color generation
  // (including delayed ones) has drained. New submissions take later colors
  // and never extend the barrier, so continuous traffic cannot starve it.
  void flush_workqueue_locked(std::unique_lock<std::mutex>& lock,
                              pool_workqueue& pwq) {
    if (stopping_) {
      return;
    }
    std::uint64_t target = pwq.work_color;
    if (target == 0 && pwq.inflight.empty() && pwq.delayed_works.empty()) {
      return;
    }
    wait_completion_locked(lock, [&pwq, target, this]() {
      return pwq.flush_color >= target &&
             (pwq.inflight.empty() ||
              pwq.inflight.begin()->first >= target) &&
             !delayed_contains_color_locked(pwq, target);
    });
  }

  static bool delayed_contains_color_locked(pool_workqueue& pwq,
                                            std::uint64_t target) {
    for (ListNode* cur = pwq.delayed_works.next; cur != &pwq.delayed_works;
         cur = cur->next) {
      work_struct* work = static_cast<work_struct*>(cur->owner);
      if (work->color < target) {
        return true;
      }
    }
    return false;
  }

  // Wait helper usable from any caller that already holds mutex_ via a
  // unique_lock (the public facade and the worker loop both do).
  template <class Predicate>
  void wait_completion_locked(std::unique_lock<std::mutex>& lock,
                              Predicate predicate) {
    while (!predicate()) {
      completion_cv_.wait(lock);
    }
  }

  void worker_loop(std::size_t index) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      register_worker_locked(index);

      while (true) {
        work_struct* work = first_runnable_locked();
        if (work == nullptr) {
          if (stopping_) {
            unregister_worker_locked();
            return;
          }
          // Idle shrink: surplus workers past min_idle expire after
          // idle_timeout without work, so the pool contracts automatically.
          bool surplus = workers_.size() > min_idle_;
          if (surplus) {
            if (worker_cv_.wait_for(lock, idle_timeout_, [this]() {
                  return stopping_ || has_runnable_locked();
                })) {
              continue;  // signalled: re-evaluate (work arrived or shutdown)
            }
            if (!stopping_ && workers_.size() > min_idle_ &&
                !has_runnable_locked()) {
              unregister_worker_locked();
              return;
            }
            continue;
          }
          worker_cv_.wait(lock, [this]() {
            return stopping_ || has_runnable_locked();
          });
          continue;
        }

        // Claim the item. PENDING is cleared before the function runs, so
        // queue_work during the function is accepted (single re-queue).
        list_remove(work->node);
        if (work->pwq != nullptr && work->seq == work->pwq->next_seq) {
          // Consume the order ticket; cancelled gaps are healed separately
          // by advance_seq_locked when items leave the pool.
          work->pwq->next_seq = work->seq + 1;
        }
        work->st = work_struct::state::RUNNING;
        Worker* self = current_worker.self;
        self->idle = false;
        --nr_idle_;
        ++nr_running_;

        std::function<void()> fn = work->func;
        lock.unlock();
        try {
          fn();
        } catch (...) {
          // A throwing work item must not tear down the pool.
        }
        lock.lock();

        --nr_running_;
        ++nr_idle_;
        self->idle = true;

        if (work->st == work_struct::state::RUNNING_REQUEUED) {
          // This round retires while a re-queued round two waits. The
          // re-queue already booked round two's color/nr_active slot, so
          // settle only the current (round-one) bookkeeping here, then
          // relink for round two.
          pool_workqueue* pwq = work->pwq;
          if (pwq != nullptr) {
            dec_inflight_locked(*pwq, work->prev_color);
            if (pwq->nr_active > 0) {
              --pwq->nr_active;
            }
            activate_one_delayed_locked(*pwq);
          }
          work->st = work_struct::state::QUEUED;
          list_insert_tail(work_list_, work->node, work);
          completion_cv_.notify_all();
          wake_or_spawn_locked();
        } else {
          finish_work_locked(*work);
          completion_cv_.notify_all();
          wake_or_spawn_locked();
        }
      }
    }
  }
};

// Logical workqueue backed by one pool_workqueue on a shared worker_pool.
// Several workqueue_struct instances can share a pool, each with its own
// max_active limit, delayed list and color generations.
class workqueue_struct {
 public:
  workqueue_struct(worker_pool& pool, std::size_t max_active) {
    pwq_.wq = this;
    pwq_.pool = &pool;
    pwq_.max_active = max_active;
  }

  explicit workqueue_struct(std::size_t max_active)
      : workqueue_struct(default_pool(), max_active) {}

  ~workqueue_struct() {
    // Kernel destroy_workqueue first flushes; do the same so no item is
    // abandoned simply because its logical queue goes away.
    worker_pool* pool = pwq_.pool;
    if (pool != nullptr) {
      std::unique_lock<std::mutex> lock(pool->mutex_);
      pool->flush_workqueue_locked(lock, pwq_);
    }
  }

  workqueue_struct(const workqueue_struct&) = delete;
  workqueue_struct& operator=(const workqueue_struct&) = delete;

  // Returns false when the item is already pending (PENDING de-duplication),
  // the pool is shutting down, or the work has no callable. A re-queue while
  // the item is executing succeeds at most once per execution.
  bool queue_work(work_struct& work) {
    std::unique_lock<std::mutex> lock(pwq_.pool->mutex_);
    return pwq_.pool->queue_work_locked(pwq_, work);
  }

  // Color generation barrier: waits for every item enqueued before this call
  // to finish. Items enqueued concurrently / afterwards take later colors and
  // never extend the barrier, so the call cannot be starved by new traffic.
  void flush_workqueue() {
    std::unique_lock<std::mutex> lock(pwq_.pool->mutex_);
    pwq_.pool->flush_workqueue_locked(lock, pwq_);
  }

  // Returns true if a pending item was removed; for a running item waits until
  // it fully retires (and cancels any re-queue performed while running).
  bool cancel_work_sync(work_struct& work) {
    std::unique_lock<std::mutex> lock(pwq_.pool->mutex_);
    return pwq_.pool->cancel_work_sync_locked(lock, work);
  }

  worker_pool& pool() const { return *pwq_.pool; }
  std::size_t max_active() const { return pwq_.max_active; }

  // Process-wide shared pool, lazily constructed. Tests and embedders that
  // want deterministic teardown should create an explicit worker_pool.
  static worker_pool& default_pool() {
    static worker_pool pool;
    return pool;
  }

 private:
  pool_workqueue pwq_;
};

}  // namespace cmwq

#endif  // CMWQ_CMWQ_H_
