#pragma once

#include "vmig/scheduler.hpp"
#include "vmig/throttle.hpp"

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

namespace vmig {

struct GuestWriterConfig {
    std::size_t thread_count = 4;
    std::uint64_t seed = 0x5EED123456789ABCULL;

    // Zero means run until stop(). Positive value limits shard iterations per
    // worker and is mainly useful for bounded benchmarks.
    std::uint64_t shard_rounds_per_thread = 0;

    std::size_t hot_page_count = 4;

    // Exclusive upper bound for written pages. Zero means the whole guest RAM.
    // A small bound is useful for deterministic mid-Post-Copy switch tests.
    PageId written_page_limit = 0;
};

// Starts N vCPU-like threads that repeatedly mutate disjoint page shards and
// mark the dirty bitmap. A shared ThrottleGate applies Auto-Converge pacing.
class ConcurrentGuestWriter {
public:
    ConcurrentGuestWriter(
        GuestMemory& memory,
        DirtyBitmapDoubleBuffer& dirty_bitmap,
        ThrottleGate* throttle = nullptr,
        GuestWriterConfig config = {});

    ~ConcurrentGuestWriter();

    ConcurrentGuestWriter(const ConcurrentGuestWriter&) = delete;
    ConcurrentGuestWriter& operator=(const ConcurrentGuestWriter&) = delete;

    void start();
    void stop();
    bool running() const noexcept { return running_.load(std::memory_order_acquire); }
    std::uint64_t writeCount() const noexcept {
        return write_count_.load(std::memory_order_relaxed);
    }

private:
    void worker(std::size_t thread_index);
    void writePageRecord(PageId page, std::uint64_t sequence, std::uint64_t& random_state);

    GuestMemory& memory_;
    DirtyBitmapDoubleBuffer& dirty_bitmap_;
    ThrottleGate* throttle_;
    GuestWriterConfig config_;

    std::vector<std::thread> threads_;
    std::atomic<bool> running_;
    std::atomic<std::uint64_t> write_count_;
};

struct FaultWorkloadConfig {
    std::size_t thread_count = 8;
    std::uint64_t requests_per_thread = 100;
    PageId first_page = 0;
    PageId last_page = 0; // 0 means target page count
    std::uint64_t seed = 0xF4A717C0FFEEULL;
    std::chrono::milliseconds fault_timeout{5000};
    // Optional gate. Workers spin until it becomes true, allowing all fault
    // threads to issue their first request simultaneously.
    std::atomic<bool>* start_gate = nullptr;
};

// Concurrent Userfaultfd-style access generator for Post-Copy tests.
class ConcurrentPageFaultGenerator {
public:
    ConcurrentPageFaultGenerator(
        PostCopyScheduler& scheduler,
        const TargetMemory& target,
        FaultWorkloadConfig config = {});

    ~ConcurrentPageFaultGenerator();

    void start();
    void join();
    std::uint64_t successfulFaults() const noexcept {
        return successful_faults_.load(std::memory_order_relaxed);
    }
    std::uint64_t timedOutFaults() const noexcept {
        return timed_out_faults_.load(std::memory_order_relaxed);
    }

private:
    void worker(std::size_t thread_index);

    PostCopyScheduler& scheduler_;
    FaultWorkloadConfig config_;
    std::size_t page_count_;
    std::vector<std::thread> threads_;
    std::atomic<std::uint64_t> successful_faults_;
    std::atomic<std::uint64_t> timed_out_faults_;
};

} // namespace vmig
