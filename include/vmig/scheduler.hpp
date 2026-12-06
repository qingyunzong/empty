#pragma once

#include "vmig/page_memory.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace vmig {

struct PostCopySchedulerStats {
    std::uint64_t high_requests = 0;
    std::uint64_t duplicate_fault_requests = 0;
    std::uint64_t high_pages_served = 0;
    std::uint64_t background_pages_served = 0;
    std::uint64_t late_background_discarded = 0;
    std::uint64_t pages_delivered = 0;
    std::uint64_t bytes_transferred = 0;
    std::uint64_t fault_timeouts = 0;
};

// Single dispatcher thread with two priority classes. Every scheduler turn
// drains the high-priority fault queue before advancing the sequential
// background cursor. Fault callers block until their page is present.
class PostCopyScheduler {
public:
    PostCopyScheduler(
        GuestMemory& source,
        TargetMemory& target,
        std::chrono::milliseconds fault_timeout = std::chrono::milliseconds{5000},
        std::chrono::nanoseconds page_delay = std::chrono::nanoseconds::zero());

    ~PostCopyScheduler();

    PostCopyScheduler(const PostCopyScheduler&) = delete;
    PostCopyScheduler& operator=(const PostCopyScheduler&) = delete;

    void start();
    void stop();
    bool waitForCompletion(
        std::chrono::milliseconds timeout = std::chrono::milliseconds{30000});

    // Synchronous Userfaultfd-style fault. Returns true when the target page is
    // present. Duplicate faults for one in-flight page are coalesced.
    bool requestFault(
        PageId page,
        std::chrono::milliseconds timeout = std::chrono::milliseconds{0});

    // Non-blocking enqueue used by deterministic scheduling tests/bridges.
    void queueFault(PageId page);

    // Simulates a background packet arriving independently. The target bitmap
    // is authoritative; an already-arrived on-demand page causes discard.
    bool injectLateBackgroundFrame(const PageFrame& frame);

    std::vector<PageId> deliveryOrder() const;
    PostCopySchedulerStats stats() const;
    bool completed() const noexcept { return completed_.load(std::memory_order_acquire); }

private:
    void workerLoop();
    bool servePage(PageId page, bool high_priority);
    void erasePendingFault(PageId page);
    void notifyFaultWaiters();
    void recordDelivery(PageId page);

    GuestMemory& source_;
    TargetMemory& target_;
    std::chrono::milliseconds default_fault_timeout_;
    std::chrono::nanoseconds page_delay_;

    std::thread worker_;
    std::atomic<bool> stopping_;
    std::atomic<bool> completed_;

    std::mutex queue_mutex_;
    std::deque<PageId> high_priority_queue_;
    std::unordered_set<PageId> pending_faults_;
    std::size_t background_cursor_;

    std::mutex arrival_mutex_;
    std::condition_variable arrival_cv_;

    std::mutex completion_mutex_;
    std::condition_variable completion_cv_;

    mutable std::mutex order_mutex_;
    std::vector<PageId> delivery_order_;

    std::atomic<std::uint64_t> stat_high_requests_;
    std::atomic<std::uint64_t> stat_duplicate_requests_;
    std::atomic<std::uint64_t> stat_high_served_;
    std::atomic<std::uint64_t> stat_background_served_;
    std::atomic<std::uint64_t> stat_late_discarded_;
    std::atomic<std::uint64_t> stat_pages_delivered_;
    std::atomic<std::uint64_t> stat_bytes_transferred_;
    std::atomic<std::uint64_t> stat_fault_timeouts_;
};

} // namespace vmig
