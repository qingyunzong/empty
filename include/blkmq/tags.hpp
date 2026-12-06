#pragma once

// Embeddable C++17 implementation of the Linux block-mq layered sbitmap
// tag allocator.  The fast path is lock-free (atomic word CAS); only the
// blocking slow path (tag exhaustion) uses a mutex + condition variable and
// implements the sbq_wait_state wake_batch batching semantics that prevent
// the classic thundering-herd wakeup storm.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace blkmq {

// Matches the most common kernel destructive-interference size (64-byte line).
inline constexpr std::size_t kCacheLineSize = 64;
inline constexpr unsigned kWordBits = 64U;

// A bit value of 1 means the tag is free, 0 means allocated.  Allocating is
// therefore an atomic clear, freeing is an atomic set.
using word_t = std::uint64_t;

struct alignas(kCacheLineSize) AllocHint {
  // Word currently preferred by this CPU (rotated to spread load across words).
  std::atomic<unsigned> word{0};
  // Bit offset inside the preferred word (per-CPU rotating starting point).
  std::atomic<unsigned> bit{0};
};

// One sbq_wait_state per group of words.  wake_batch is the watermark: that
// many freed tags must be produced before a sleeping batch is woken.
struct alignas(kCacheLineSize) SbqWaitState {
  mutable std::mutex lock;
  std::condition_variable cv;
  unsigned wait_cnt = 0;    // currently sleeping waiters
  unsigned wake_index = 0;  // round-robin start for multi-state scans
  unsigned budget = 0;      // frees accumulated toward the watermark
  unsigned inflight = 0;    // waiters woken and spinning for a tag
  std::uint64_t gen = 0;    // generation counter, defeats stale wakeups
};

struct alignas(kCacheLineSize) SbitmapWord {
  std::atomic<word_t> word{0};
};

enum class HintPolicy {
  // Per-CPU pseudo-random word/bit selection (default, mirrors sbitmap).
  kRandom,
  // Strict round-robin rotation across words.
  kRoundRobin,
};

struct TagQueueConfig {
  unsigned nr_tags = 128U;
  unsigned reserved_tags = 0U;
  unsigned wake_batch = 8U;
  HintPolicy policy = HintPolicy::kRandom;
  // Number of wait states; 0 picks a kernel-like default.
  unsigned nr_wait_queues = 0U;
};

class SbitmapQueue {
 public:
  static constexpr int kNoTag = -1;

  explicit SbitmapQueue(TagQueueConfig cfg = {})
      : cfg_(normalize(cfg)),
        normal_depth_(cfg_.nr_tags - cfg_.reserved_tags),
        words_per_pool_(word_count(normal_depth_)),
        shallow_depth_(normal_depth_),
        words_(static_cast<std::size_t>(words_per_pool_) * 2U),
        hints_(cfg_.policy == HintPolicy::kRandom ? hint_count() : 0U),
        wait_states_(std::max(
            1U, cfg_.nr_wait_queues == 0U
                    ? std::max(1U, std::min(words_per_pool_,
                                            std::thread::hardware_concurrency() /
                                                4U))
                    : cfg_.nr_wait_queues)) {
    init_pool(/*reserved=*/false, normal_depth_);
    init_pool(/*reserved=*/true, cfg_.reserved_tags);
  }

  SbitmapQueue(const SbitmapQueue&) = delete;
  SbitmapQueue& operator=(const SbitmapQueue&) = delete;

  // Lock-free fast path.  Returns kNoTag when no tag is currently free.
  //
  // cpu         : submitting CPU id (selects the per-CPU alloc hint).
  // shallow     : async I/O uses the shallow mask so it can never consume the
  //               headroom reserved for sync reads.
  // use_reserved: allocate from the reserved/sync segment instead.
  int try_allocate(unsigned cpu, bool shallow = false,
                   bool use_reserved = false) noexcept {
    const bool reserved = use_reserved && cfg_.reserved_tags != 0U;
    const unsigned depth = reserved ? cfg_.reserved_tags : normal_depth_;
    const unsigned base = reserved ? words_per_pool_ : 0U;
    const unsigned limit =
        reserved ? depth
                 : (shallow ? std::min(shallow_depth_.load(
                                          std::memory_order_relaxed),
                                      depth)
                            : depth);
    if (limit == 0U) return kNoTag;

    AllocHint& hint = get_hint(cpu);
    const unsigned start_word =
        hint.word.load(std::memory_order_relaxed) % words_per_pool_;

    for (unsigned scan = 0; scan < words_per_pool_; ++scan) {
      const unsigned local_word =
          (start_word + scan) % words_per_pool_;
      const unsigned word_idx = base + local_word;
      // 'limit' is global; derive how many low bits of THIS word are valid so
      // a shallow (or partial final-word) cap can never expose a higher tag.
      const unsigned first_bit = local_word * kWordBits;
      const unsigned usable_bits =
          first_bit >= limit ? 0U
                             : std::min(kWordBits, limit - first_bit);
      if (usable_bits == 0U) continue;

      const unsigned start_bit =
          hint.bit.load(std::memory_order_relaxed) % usable_bits;
      int bit = word_try_get(word_idx, usable_bits, start_bit);
      if (bit >= 0) {
        rotate_hint(hint, local_word, static_cast<unsigned>(bit));
        return static_cast<int>(
            tag_of(reserved, local_word, static_cast<unsigned>(bit)));
      }
    }
    return kNoTag;
  }

  // Blocking allocation with wake_batch batching.  timeout_ms < 0 waits
  // forever; 0 behaves like try_allocate; > 0 bounds the wait.
  int allocate(unsigned cpu, bool shallow = false,
               bool use_reserved = false, int timeout_ms = -1) {
    int tag = try_allocate(cpu, shallow, use_reserved);
    if (tag != kNoTag || timeout_ms == 0) return tag;

    const bool reserved = use_reserved && cfg_.reserved_tags != 0U;
    SbqWaitState& ws = wait_state_for(cpu);
    std::unique_lock<std::mutex> guard(ws.lock);
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (timeout_ms > 0) {
      deadline.emplace(std::chrono::steady_clock::now() +
                       std::chrono::milliseconds(timeout_ms));
    }

    while (true) {
      tag = try_allocate(cpu, shallow, reserved);
      if (tag != kNoTag) return tag;

      // A batch is already spinning on the fast path.  Join it instead of
      // consuming another wake budget (this is the anti-thundering-herd gate).
      if (ws.inflight != 0U) {
        if (deadline) {
          if (ws.cv.wait_until(guard, *deadline) ==
              std::cv_status::timeout) {
            return kNoTag;
          }
        } else {
          ws.cv.wait(guard);
        }
        continue;
      }

      const std::uint64_t my_gen = ws.gen;
      ++ws.wait_cnt;
      const bool woke =
          deadline
              ? ws.cv.wait_until(guard, *deadline,
                                 [&] { return ws.gen != my_gen; })
              : (ws.cv.wait(guard,
                             [&] { return ws.gen != my_gen; }),
                 true);
      --ws.wait_cnt;
      if (!woke) return kNoTag;

      // We were handed the single inflight batch slot.  Spin once on the
      // lock-free fast path; on failure pass the slot to the next waiter.
      if (ws.inflight != 0U) --ws.inflight;
      tag = try_allocate(cpu, shallow, reserved);
      if (tag != kNoTag) return tag;
      if (ws.wait_cnt != 0U && ws.inflight == 0U &&
          ws.budget >= cfg_.wake_batch) {
        ws.budget = 0U;
        ws.inflight = 1U;
        ++ws.gen;
        ws.cv.notify_one();
      }
    }
  }

  // Return a tag previously handed out by try_allocate/allocate.
  void put(int tag) noexcept {
    if (tag < 0) return;
    const unsigned utag = static_cast<unsigned>(tag);
    const bool reserved = utag >= normal_depth_;
    const unsigned local = reserved ? utag - normal_depth_ : utag;
    const unsigned local_word = local / kWordBits;
    const unsigned bit = local % kWordBits;
    const word_t mask = word_t{1} << bit;

    SbitmapWord& sw = words_[(reserved ? words_per_pool_ : 0U) + local_word];
    word_t old = sw.word.load(std::memory_order_relaxed);
    while (!sw.word.compare_exchange_weak(old, old | mask,
                                          std::memory_order_release,
                                          std::memory_order_relaxed)) {
    }
    wake_one(local_word);
  }

  // Async-write shallow depth (<= normal pool depth).  Sync reads use the
  // full depth and therefore always keep (depth - shallow) tags available.
  void set_shallow_depth(unsigned depth) noexcept {
    shallow_depth_.store(std::min(depth, normal_depth_),
                         std::memory_order_relaxed);
  }
  unsigned shallow_depth() const noexcept {
    return shallow_depth_.load(std::memory_order_relaxed);
  }

  unsigned nr_tags() const noexcept { return cfg_.nr_tags; }
  unsigned reserved_tags() const noexcept { return cfg_.reserved_tags; }
  unsigned normal_tags() const noexcept { return normal_depth_; }
  unsigned wake_batch() const noexcept { return cfg_.wake_batch; }
  unsigned nr_wait_queues() const noexcept {
    return static_cast<unsigned>(wait_states_.size());
  }

  // O(words) test helper: number of tags currently handed out.
  unsigned allocated_count() const noexcept {
    unsigned free_bits = 0U;
    for (const SbitmapWord& sw : words_) {
      free_bits += static_cast<unsigned>(__builtin_popcountll(
          sw.word.load(std::memory_order_acquire)));
    }
    return cfg_.nr_tags - free_bits;
  }

  unsigned sleeping_waiters() const noexcept {
    unsigned total = 0U;
    for (const SbqWaitState& ws : wait_states_) {
      std::lock_guard<std::mutex> guard(ws.lock);
      total += ws.wait_cnt;
    }
    return total;
  }

 private:
  static unsigned hint_count() {
    const unsigned hc = std::thread::hardware_concurrency();
    return hc == 0U ? 1U : hc;
  }

  static TagQueueConfig normalize(TagQueueConfig cfg) {
    if (cfg.nr_tags == 0U) cfg.nr_tags = 1U;
    if (cfg.reserved_tags > cfg.nr_tags) cfg.reserved_tags = cfg.nr_tags;
    if (cfg.wake_batch == 0U) cfg.wake_batch = 1U;
    return cfg;
  }

  static unsigned word_count(unsigned depth) noexcept {
    return (depth + kWordBits - 1U) / kWordBits;
  }

  void init_pool(bool reserved, unsigned depth) {
    const unsigned base = reserved ? words_per_pool_ : 0U;
    for (unsigned w = 0; w < words_per_pool_; ++w) {
      const unsigned usable = usable_in_word(depth, w);
      const word_t full =
          usable == kWordBits
              ? std::numeric_limits<word_t>::max()
              : ((word_t{1} << usable) - word_t{1});
      words_[base + w].word.store(full, std::memory_order_relaxed);
    }
  }

  unsigned usable_in_word(unsigned depth, unsigned word) const noexcept {
    if (word >= words_per_pool_) return 0U;
    const unsigned first = word * kWordBits;
    if (first >= depth) return 0U;
    return std::min(kWordBits, depth - first);
  }

  AllocHint& get_hint(unsigned cpu) noexcept {
    if (cfg_.policy == HintPolicy::kRoundRobin || hints_.empty()) {
      return round_robin_hint_;
    }
    return hints_[cpu % hints_.size()];
  }

  void rotate_hint(AllocHint& hint, unsigned word, unsigned bit) noexcept {
    if (cfg_.policy == HintPolicy::kRoundRobin) {
      hint.word.store((word + 1U) % words_per_pool_,
                      std::memory_order_relaxed);
      return;
    }
    // Per-CPU pseudo-random rotation keeps distinct CPUs on distinct words /
    // bits, eliminating cross-core cache-line ping pong.
    unsigned cur_w = hint.word.load(std::memory_order_relaxed);
    unsigned cur_b = hint.bit.load(std::memory_order_relaxed);
    cur_w = (cur_w * 1103515245U + 12345U + bit) % words_per_pool_;
    cur_b = (cur_b * 1664525U + 1013904223U + bit) % kWordBits;
    hint.word.store(cur_w, std::memory_order_relaxed);
    hint.bit.store(cur_b, std::memory_order_relaxed);
  }

  unsigned tag_of(bool reserved, unsigned local_word,
                  unsigned bit) const noexcept {
    return (reserved ? normal_depth_ : 0U) +
           local_word * kWordBits + bit;
  }

  // Lock-free clear of one free bit inside [0, usable_bits).
  int word_try_get(unsigned word_idx, unsigned usable_bits,
                   unsigned start) noexcept {
    SbitmapWord& sw = words_[word_idx];
    const word_t usable_mask =
        usable_bits == kWordBits
            ? std::numeric_limits<word_t>::max()
            : ((word_t{1} << usable_bits) - word_t{1});

    word_t current = sw.word.load(std::memory_order_relaxed);
    while (true) {
      const word_t avail = current & usable_mask;
      if (avail == 0U) return -1;

      // Examine free bits beginning at 'start' and wrapping, but never select
      // an out-of-range bit in a partial final word.
      unsigned bit;
      if (start == 0U) {
        bit = static_cast<unsigned>(__builtin_ctzll(avail));
      } else {
        const word_t tail = avail >> start;  // bits [start, 64)
        if (tail != 0U) {
          bit = start + static_cast<unsigned>(__builtin_ctzll(tail));
        } else {
          const word_t head = avail & ((word_t{1} << start) - word_t{1});
          if (head == 0U) return -1;
          bit = static_cast<unsigned>(__builtin_ctzll(head));
        }
      }
      const word_t mask = word_t{1} << bit;
      const word_t desired = current & ~mask;
      // On failure the CAS writes the fresh observed value into 'current',
      // so the next iteration re-evaluates that exact value (no extra load).
      if (sw.word.compare_exchange_weak(current, desired,
                                        std::memory_order_acquire,
                                        std::memory_order_relaxed)) {
        return static_cast<int>(bit);
      }
    }
  }

  SbqWaitState& wait_state_for(unsigned cpu) noexcept {
    return wait_states_[cpu % wait_states_.size()];
  }

  // Batch wakeup: frees accumulate up to wake_batch before one waiter is
  // woken, and at most one free wakes one waiter (no thundering herd).
  void wake_one(unsigned local_word) noexcept {
    SbqWaitState& ws =
        wait_states_[(local_word + ws_scan_.fetch_add(
                                      1U, std::memory_order_relaxed)) %
                     wait_states_.size()];
    std::lock_guard<std::mutex> guard(ws.lock);
    ++ws.budget;
    // A batch is spinning, or the watermark has not been reached: keep
    // accumulating frees without issuing any wakeup.
    if (ws.inflight != 0U || ws.wait_cnt == 0U ||
        ws.budget < cfg_.wake_batch) {
      return;
    }
    ws.budget = 0U;
    ws.inflight = 1U;
    ++ws.gen;
    ws.cv.notify_one();
  }

  TagQueueConfig cfg_;
  const unsigned normal_depth_;
  const unsigned words_per_pool_;
  std::atomic<unsigned> shallow_depth_;
  std::vector<SbitmapWord> words_;          // normal pool then reserved pool
  std::vector<AllocHint> hints_;            // per-CPU hints (random policy)
  AllocHint round_robin_hint_;              // shared hint (rr policy)
  std::vector<SbqWaitState> wait_states_;
  std::atomic<unsigned> ws_scan_{0};        // round-robin wait-state picker
};

}  // namespace blkmq
