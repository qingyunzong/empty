#pragma once

// Embeddable blk-mq engine: combines the sbitmap tag allocator, ctx->hctx
// topology, per-hctx elevator and the full submit/dispatch/requeue/complete
// state machine.

#include <cassert>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "elevator.hpp"
#include "request.hpp"
#include "tags.hpp"
#include "topology.hpp"

namespace blkmq {

struct BlkMqConfig {
  unsigned nr_cpus = 8U;
  unsigned nr_hw_queues = 4U;
  unsigned queue_depth = 128U;      // total tags
  unsigned reserved_tags = 16U;    // sync/headroom segment
  unsigned shallow_depth = 96U;    // async-write cap inside normal pool
  unsigned wake_batch = 8U;
  ElevatorLimits limits{};
  HintPolicy policy = HintPolicy::kRandom;
};

struct alignas(kCacheLineSize) HwCtx {
  explicit HwCtx(ElevatorLimits limits) : elevator(limits) {}
  std::mutex lock;
  Elevator elevator;
  std::deque<Request*> dispatch;    // requeue + ready requests, FIFO
  unsigned in_flight = 0U;          // handed to driver, not yet completed
};

class BlockMQ {
 public:
  explicit BlockMQ(BlkMqConfig cfg = {})
      : cfg_(cfg),
        tags_({cfg.queue_depth, cfg.reserved_tags, cfg.wake_batch,
                cfg.policy, 0U}),
        topology_(cfg.nr_cpus, cfg.nr_hw_queues),
        hctx_(make_hctx(cfg)),
        pool_(make_pool(cfg.queue_depth)),
        free_list_(make_free_list(pool_)) {
    tags_.set_shallow_depth(cfg.shallow_depth);
  }

  BlockMQ(const BlockMQ&) = delete;
  BlockMQ& operator=(const BlockMQ&) = delete;

  const SbitmapQueue& tags() const noexcept { return tags_; }
  SbitmapQueue& tags() noexcept { return tags_; }
  const CpuTopology& topology() const noexcept { return topology_; }
  unsigned nr_hctx() const noexcept { return topology_.nr_hw_queues(); }

  void set_shallow_depth(unsigned depth) { tags_.set_shallow_depth(depth); }

  // Optional hook invoked with a tag immediately before it is returned to the
  // sbitmap (merge release or completion), so per-tag bookkeeping can retire
  // strictly before the tag becomes re-allocatable.
  void set_tag_freed_hook(std::function<void(int)> hook) {
    tag_freed_hook_ = std::move(hook);
  }

  // Hot-plug re-map.  Storage never shrinks below the high-water mark so
  // requests already dispatched on an old hctx keep a valid queue; only the
  // CPU->hctx mapping changes.
  void remap(unsigned new_nr_hw_queues) {
    topology_.remap(new_nr_hw_queues);
    if (new_nr_hw_queues > hctx_.size()) {
      for (unsigned i = static_cast<unsigned>(hctx_.size());
           i < new_nr_hw_queues; ++i) {
        hctx_.emplace_back(std::make_unique<HwCtx>(cfg_.limits));
      }
    }
  }

  // Allocate a tag without blocking (drives the lockless fast path).
  int alloc_tag(unsigned cpu, bool async_write = false,
                bool reserved = false) {
    return tags_.try_allocate(cpu, async_write, reserved);
  }

  // Blocking variant for the sync/slow path.
  int alloc_tag_wait(unsigned cpu, bool reserved, int timeout_ms = -1) {
    return tags_.allocate(cpu, /*shallow=*/false, reserved, timeout_ms);
  }

  // Submit an already tag-bearing request into the mapped hctx elevator.
  // Tags of requests absorbed by a merge are released immediately and the
  // absorbed requests are returned for accounting.
  InsertResult submit(Request* r,
                      std::vector<Request*>* absorbed = nullptr) {
    assert(r->tag >= 0);
    r->hctx = topology_.hctx_for_cpu(r->cpu);
    r->state = ReqState::kElevator;
    HwCtx& hx = *hctx_[r->hctx];
    std::lock_guard<std::mutex> guard(hx.lock);
    // Always materialise the absorbed list so merged-away tags/slots are
    // released even when the caller did not ask for the list.
    std::vector<Request*> retired;
    InsertResult result = hx.elevator.insert(r, &retired);
    if (absorbed) absorbed->insert(absorbed->end(), retired.begin(),
                                   retired.end());
    for (Request* dead : retired) {
      free_tag(dead->tag);
      dead->tag = -1;
      release_request(dead);  // absorbed bio ends; slot is reusable
    }
    return result;
  }

  // Convenience: allocate tag then submit.  Returns nullptr on tag
  // exhaustion (caller retries or blocks on alloc_tag_wait).
  Request* submit_new(unsigned cpu, Op op, std::uint64_t sector,
                      std::uint32_t nr_sectors, std::uint32_t segments,
                      bool async_write = false, bool reserved = false,
                      std::vector<Request*>* absorbed = nullptr) {
    const int tag = tags_.try_allocate(cpu, async_write, reserved);
    if (tag == SbitmapQueue::kNoTag) return nullptr;
    Request* r = acquire_request();
    if (r == nullptr) {
      free_tag(tag);
      return nullptr;
    }
    *r = Request{};
    r->sector = sector;
    r->nr_sectors = nr_sectors;
    r->segments = segments;
    r->op = op;
    r->tag = tag;
    r->cpu = cpu;
    const InsertResult result = submit(r, absorbed);
    if (result == InsertResult::kRejected) {
      // Illegal overlapping bio: the elevator refused it, so retire its tag
      // and request slot rather than leaking them.
      r->tag = -1;
      free_tag(tag);
      release_request(r);
      return nullptr;
    }
    return r;
  }

  // Pull up to max_requests requests from an hctx into the driver.  Requeued
  // requests (which kept their original tag) are always served first.
  std::vector<Request*> dispatch(unsigned hctx, unsigned max_requests = 32U) {
    std::vector<Request*> out;
    HwCtx& hx = *hctx_[hctx];
    std::lock_guard<std::mutex> guard(hx.lock);
    while (out.size() < max_requests) {
      Request* r = nullptr;
      if (!hx.dispatch.empty()) {
        r = hx.dispatch.front();
        hx.dispatch.pop_front();
      } else {
        r = hx.elevator.pop_front();
      }
      if (r == nullptr) break;
      r->state = ReqState::kDispatched;
      ++hx.in_flight;
      out.push_back(r);
    }
    return out;
  }

  // Device busy (BLK_STS_RESOURCE): the request keeps its tag and is pushed
  // back to the head of the hctx dispatch queue for re-dispatch.
  void requeue(Request* r) {
    assert(r->tag >= 0);
    HwCtx& hx = *hctx_[r->hctx];
    std::lock_guard<std::mutex> guard(hx.lock);
    assert(hx.in_flight > 0U);
    --hx.in_flight;
    r->state = ReqState::kRequeued;
    hx.dispatch.push_front(r);
  }

  // Normal completion: release the unique tag and retire the request slot.
  void complete(Request* r) {
    assert(r->tag >= 0);
    HwCtx& hx = *hctx_[r->hctx];
    {
      std::lock_guard<std::mutex> guard(hx.lock);
      assert(hx.in_flight > 0U);
      --hx.in_flight;
    }
    r->state = ReqState::kComplete;
    const int tag = r->tag;
    r->tag = -1;
    free_tag(tag);  // may batch-wake blocked allocators
    release_request(r);
  }

  unsigned in_flight(unsigned hctx) {
    std::lock_guard<std::mutex> guard(hctx_[hctx]->lock);
    return hctx_[hctx]->in_flight;
  }

  std::size_t elevator_depth(unsigned hctx) {
    std::lock_guard<std::mutex> guard(hctx_[hctx]->lock);
    return hctx_[hctx]->elevator.size();
  }

  std::size_t dispatch_depth(unsigned hctx) {
    std::lock_guard<std::mutex> guard(hctx_[hctx]->lock);
    return hctx_[hctx]->dispatch.size();
  }

  // Pop a stable request slot (its address never changes while the request is
  // in flight, even if its tag is recycled through an elevator merge).
  Request* acquire_request() {
    std::lock_guard<std::mutex> guard(pool_lock_);
    if (free_list_.empty()) return nullptr;
    Request* r = free_list_.back();
    free_list_.pop_back();
    return r;
  }

  void release_request(Request* r) {
    std::lock_guard<std::mutex> guard(pool_lock_);
    free_list_.push_back(r);
  }

  // Single tag-return path: retire bookkeeping before the sbitmap can hand
  // the tag out again, then release it.
  void free_tag(int tag) {
    if (tag < 0) return;
    if (tag_freed_hook_) tag_freed_hook_(tag);
    tags_.put(tag);
  }

  // Build a request around an externally obtained tag (test/direct API).
  Request* submit_tagged(int tag, unsigned cpu, Op op, std::uint64_t sector,
                         std::uint32_t nr_sectors, std::uint32_t segments,
                         std::vector<Request*>* absorbed = nullptr) {
    if (tag < 0) return nullptr;
    Request* r = acquire_request();
    if (r == nullptr) {
      free_tag(tag);
      return nullptr;
    }
    *r = Request{};
    r->sector = sector;
    r->nr_sectors = nr_sectors;
    r->segments = segments;
    r->op = op;
    r->tag = tag;
    r->cpu = cpu;
    const InsertResult result = submit(r, absorbed);
    if (result == InsertResult::kRejected) {
      // Illegal overlapping bio: retire its tag and request slot.
      r->tag = -1;
      free_tag(tag);
      release_request(r);
      return nullptr;
    }
    return r;
  }

  std::size_t free_request_count() {
    std::lock_guard<std::mutex> guard(pool_lock_);
    return free_list_.size();
  }

private:
  static std::vector<std::unique_ptr<HwCtx>> make_hctx(
      const BlkMqConfig& cfg) {
    std::vector<std::unique_ptr<HwCtx>> v;
    v.reserve(cfg.nr_hw_queues);
    for (unsigned i = 0; i < cfg.nr_hw_queues; ++i) {
      v.emplace_back(std::make_unique<HwCtx>(cfg.limits));
      }
      return v;
    }

    static std::vector<std::unique_ptr<Request>> make_pool(unsigned depth) {
      std::vector<std::unique_ptr<Request>> pool;
      pool.reserve(depth);
      for (unsigned i = 0; i < depth; ++i) {
        pool.emplace_back(std::make_unique<Request>());
      }
      return pool;
    }

    static std::vector<Request*> make_free_list(
        const std::vector<std::unique_ptr<Request>>& pool) {
      std::vector<Request*> fl;
      fl.reserve(pool.size());
      for (const auto& slot : pool) fl.push_back(slot.get());
      return fl;
    }

  BlkMqConfig cfg_;
  SbitmapQueue tags_;
  CpuTopology topology_;
  std::vector<std::unique_ptr<HwCtx>> hctx_;
  std::vector<std::unique_ptr<Request>> pool_;
  std::mutex pool_lock_;
  std::vector<Request*> free_list_;
  std::function<void(int)> tag_freed_hook_;
};

}  // namespace blkmq
