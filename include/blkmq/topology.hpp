#pragma once

// ctx -> hctx multi-queue topology.  Supports nr_hw_queues < nr_cpus
// (many-to-one mapping) and hot-plug re-mapping of live CPUs.

#include <atomic>
#include <cstddef>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace blkmq {

class CpuTopology {
 public:
  CpuTopology(unsigned nr_cpus, unsigned nr_hw_queues)
      : nr_cpus_(nr_cpus == 0U ? 1U : nr_cpus),
        nr_hw_queues_(nr_hw_queues == 0U ? 1U : nr_hw_queues),
        mapping_(nr_cpus_) {
    remap(nr_hw_queues_);
  }

  unsigned nr_cpus() const noexcept { return nr_cpus_; }

  unsigned nr_hw_queues() const noexcept {
    std::shared_lock<std::shared_mutex> guard(lock_);
    return nr_hw_queues_.load(std::memory_order_relaxed);
  }

  // Hot-plug: change the hardware queue count and rebuild every CPU mapping
  // atomically with respect to in-flight ctx->hctx lookups.
  void remap(unsigned new_nr_hw_queues) {
    if (new_nr_hw_queues == 0U) new_nr_hw_queues = 1U;
    std::unique_lock<std::shared_mutex> guard(lock_);
    nr_hw_queues_.store(new_nr_hw_queues, std::memory_order_release);
    mapping_.resize(nr_cpus_);
    for (unsigned cpu = 0; cpu < nr_cpus_; ++cpu) {
      mapping_[cpu] = cpu % new_nr_hw_queues;
    }
    generation_.fetch_add(1U, std::memory_order_acq_rel);
  }

  // Hot-plug: grow/shrink the set of present CPUs, preserving existing
  // mappings where the CPU id is retained.
  void set_nr_cpus(unsigned new_nr_cpus) {
    if (new_nr_cpus == 0U) new_nr_cpus = 1U;
    std::unique_lock<std::shared_mutex> guard(lock_);
    const unsigned queues = nr_hw_queues_.load(std::memory_order_relaxed);
    mapping_.resize(new_nr_cpus);
    for (unsigned cpu = nr_cpus_; cpu < new_nr_cpus; ++cpu) {
      mapping_[cpu] = cpu % queues;
    }
    nr_cpus_ = new_nr_cpus;
    generation_.fetch_add(1U, std::memory_order_acq_rel);
  }

  // Hot lookup: cheap shared lock, safe under concurrent remap().
  unsigned hctx_for_cpu(unsigned cpu) const {
    std::shared_lock<std::shared_mutex> guard(lock_);
    return mapping_[cpu % nr_cpus_];
  }

  unsigned generation() const noexcept {
    return generation_.load(std::memory_order_acquire);
  }

  // Number of CPUs pinned to a given hardware queue.
  unsigned cpus_on_hctx(unsigned hctx) const {
    std::shared_lock<std::shared_mutex> guard(lock_);
    unsigned count = 0U;
    for (unsigned q : mapping_) {
      if (q == hctx) ++count;
    }
    return count;
  }

 private:
  unsigned nr_cpus_;
  std::atomic<unsigned> nr_hw_queues_;
  mutable std::shared_mutex lock_;
  std::vector<unsigned> mapping_;
  std::atomic<unsigned> generation_{0U};
};

}  // namespace blkmq
