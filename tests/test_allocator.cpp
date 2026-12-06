#include "csalloc/caching_allocator.h"
#include "csalloc/mock_backend.h"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <condition_variable>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                    \
    do {                                                                    \
        ++g_checks;                                                         \
        if (!(condition)) {                                                 \
            ++g_failures;                                                   \
            std::cerr << "CHECK failed: " #condition << " (" << __FILE__    \
                      << ":" << __LINE__ << ")\n";                          \
        }                                                                   \
    } while (0)

using csalloc::AllocatorConfig;
using csalloc::AllocatorStats;
using csalloc::CachingAllocator;
using csalloc::MockBackend;
using csalloc::OutOfMemoryError;
using csalloc::Stream;

constexpr std::size_t MB = csalloc::kMB;

AllocatorConfig test_config() {
    AllocatorConfig config;
    config.small_size = 2 * MB;
    config.min_segment = 1 * MB;
    config.max_grown_segment = 4 * MB;
    config.alignment = 512;
    return config;
}

struct Range {
    char* start;
    char* end;
};

bool overlaps(const Range& lhs, const Range& rhs) {
    return lhs.start < rhs.end && rhs.start < lhs.end;
}

// Deterministic overlap tracker for all blocks the allocator considers live
// (allocated) or deferred (limbo): such ranges must never intersect.
class RangeRegistry {
public:
    void add(char* ptr, std::size_t size) {
        Range range{ptr, ptr + size};
        for (const Range& existing : ranges_) {
            CHECK(!overlaps(existing, range));
        }
        ranges_.push_back(range);
    }

    void remove(char* ptr) {
        for (auto it = ranges_.begin(); it != ranges_.end(); ++it) {
            if (it->start == ptr) {
                ranges_.erase(it);
                return;
            }
        }
        CHECK(false);  // freeing an untracked pointer
    }

    bool contains(char* ptr) const {
        for (const Range& range : ranges_) {
            if (ptr >= range.start && ptr < range.end) {
                return true;
            }
        }
        return false;
    }

    bool empty() const { return ranges_.empty(); }

private:
    std::vector<Range> ranges_;
};

void test_basic_allocate_and_align() {
    MockBackend backend;
    CachingAllocator allocator(backend, test_config());

    void* raw = allocator.allocate(100);
    CHECK(raw != nullptr);
    CHECK((reinterpret_cast<std::uintptr_t>(raw) & 511U) == 0U);

    AllocatorStats stats = allocator.stats();
    CHECK(stats.active_bytes == 512U);
    CHECK(stats.reserved_bytes >= 512U);
    CHECK(stats.segment_count == 1U);

    allocator.deallocate(raw);
    CHECK(allocator.stats().active_bytes == 0U);

    // Same request is served from the cached block without a new segment.
    void* again = allocator.allocate(100);
    CHECK(again == raw);
    allocator.deallocate(again);
    CHECK(allocator.stats().active_bytes == 0U);
    CHECK(backend.live_allocations() >= 1U);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
    CHECK(backend.live_allocations() == 0U);
}

void test_max_split_size_preserves_oversized_blocks() {
    MockBackend backend;
    AllocatorConfig config = test_config();
    config.min_segment = 4 * MB;
    config.max_grown_segment = 4 * MB;
    config.max_split_size = MB;  // 1 MB cap
    CachingAllocator allocator(backend, config);

    // Warm a segment, then release it so one full 4 MB free block exists.
    void* warm = allocator.allocate(256 * 1024);
    allocator.deallocate(warm);
    CHECK(allocator.stats().segment_count == 1U);

    // Carving a 100 KiB block out of 4 MB would leave ~3.9 MB > cap, so the
    // strict best-fit pass must skip the block and emptyCache must reclaim the
    // segment before a fresh one is created.
    void* small = allocator.allocate(100 * 1024);
    CHECK(small != nullptr);
    CHECK(allocator.stats().segment_count == 1U);
    CHECK(backend.bytes_in_use() == 4 * MB);
    allocator.deallocate(small);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_max_split_disabled_splits_in_place() {
    MockBackend backend;
    AllocatorConfig config = test_config();
    config.min_segment = 4 * MB;
    config.max_grown_segment = 4 * MB;
    config.max_split_size = 0;
    CachingAllocator allocator(backend, config);

    void* warm = allocator.allocate(256 * 1024);
    allocator.deallocate(warm);

    std::size_t calls_before = backend.total_allocate_calls();
    void* small = allocator.allocate(100 * 1024);
    CHECK(small == warm);
    CHECK(backend.total_allocate_calls() == calls_before);
    allocator.deallocate(small);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_max_split_large_pool_path() {
    MockBackend backend;
    AllocatorConfig config = test_config();
    config.small_size = 1 * MB;
    config.min_segment = 8 * MB;
    config.max_grown_segment = 8 * MB;
    config.max_split_size = 2 * MB;
    CachingAllocator allocator(backend, config);

    // Build one free 8 MB block in the large pool.
    void* warm = allocator.allocate(6 * MB);
    allocator.deallocate(warm);
    CHECK(allocator.stats().segment_count == 1U);

    // Requesting 3 MB would leave 5 MB, above the 2 MB cap: the guarded
    // best-fit passes reject the block, emptyCache releases the idle segment
    // and a fresh segment is created instead of fragmenting the old one.
    std::size_t calls_before = backend.total_allocate_calls();
    void* guarded = allocator.allocate(3 * MB);
    CHECK(guarded != nullptr);
    CHECK(allocator.stats().segment_count == 1U);
    CHECK(backend.bytes_in_use() == 8 * MB);
    CHECK(backend.total_allocate_calls() == calls_before + 1U);
    allocator.deallocate(guarded);

    // A request whose remainder is within the cap (8 MB - 7 MB = 1 MB) is
    // allowed to split the existing free block in place.
    calls_before = backend.total_allocate_calls();
    void* in_place = allocator.allocate(6 * MB);
    CHECK(in_place != nullptr);
    CHECK(allocator.stats().segment_count == 1U);
    CHECK(backend.total_allocate_calls() == calls_before);
    allocator.deallocate(in_place);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_oom_recovery_via_event_drain() {
    MockBackend backend(6 * MB);
    CachingAllocator allocator(backend, test_config());

    const Stream compute{1};
    const Stream comm{2};

    void* ptr = allocator.allocate(4 * MB, compute);
    allocator.record_stream(ptr, comm);
    allocator.deallocate(ptr);
    CHECK(allocator.stats().limbo_block_count == 1U);

    // Backend is still full; the OOM fallback drains the completed events and
    // reuses the cached block without touching the backend again.
    backend.complete_stream(comm);
    std::size_t calls_before = backend.total_allocate_calls();
    void* recovered = allocator.allocate(4 * MB, compute);
    CHECK(recovered == ptr);
    CHECK(backend.total_allocate_calls() == calls_before);

    allocator.deallocate(recovered);
    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_oom_recovery_via_empty_cache() {
    MockBackend backend(8 * MB);
    CachingAllocator allocator(backend, test_config());

    void* cached = allocator.allocate(2 * MB);
    allocator.deallocate(cached);

    // A 5 MB request cannot fit the cached 2 MB segment. The fallback empties
    // the cache and then obtains a fresh 5 MB-capable segment.
    void* large = allocator.allocate(5 * MB);
    CHECK(large != nullptr);
    CHECK(backend.bytes_in_use() <= 8 * MB);

    allocator.deallocate(large);
    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_oom_raises_after_fallback_exhausted() {
    MockBackend backend(1 * MB);
    CachingAllocator allocator(backend, test_config());

    bool threw = false;
    try {
        (void)allocator.allocate(4 * MB);
    } catch (const OutOfMemoryError&) {
        threw = true;
    }
    CHECK(threw);
}

void test_stats_fragmentation_and_logging() {
    std::ostringstream log;
    MockBackend backend(16 * MB);
    CachingAllocator allocator(backend, test_config(), &log);

    void* ptr = allocator.allocate(256 * 1024);
    AllocatorStats live = allocator.stats();
    CHECK(live.active_bytes == 256U * 1024U);
    CHECK(live.reserved_bytes >= 256U * 1024U);
    CHECK(live.fragmentation_ratio() >= 0.0);
    CHECK(live.fragmentation_ratio() <= 1.0);

    // Force the OOM fallback logging path.
    bool threw = false;
    try {
        (void)allocator.allocate(32 * MB);
    } catch (const OutOfMemoryError&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(log.str().find("draining completed cross-stream events") !=
          std::string::npos);
    CHECK(log.str().find("emptyCache releasing idle segments") !=
          std::string::npos);

    allocator.deallocate(ptr);
    allocator.empty_cache();
    CHECK(allocator.stats().reserved_bytes == 0U);
    CHECK(allocator.stats().fragmentation_ratio() == 0.0);

    std::string report = allocator.stats_string();
    CHECK(report.find("active=0") != std::string::npos);
    CHECK(report.find("fragmentation=0.0000") != std::string::npos);
}

void test_invalid_pointer_usage_rejected() {
    MockBackend backend;
    CachingAllocator allocator(backend, test_config());

    int stack_value = 0;
    bool threw_free = false;
    try {
        allocator.deallocate(&stack_value);
    } catch (const std::invalid_argument&) {
        threw_free = true;
    }
    CHECK(threw_free);

    bool threw_record = false;
    try {
        allocator.record_stream(&stack_value, Stream{9});
    } catch (const std::invalid_argument&) {
        threw_record = true;
    }
    CHECK(threw_record);

    allocator.empty_cache();
}

void test_best_fit_split_and_coalesce() {
    MockBackend backend;
    CachingAllocator allocator(backend, test_config());

    void* a = allocator.allocate(200 * 1024);
    void* b = allocator.allocate(200 * 1024);
    void* c = allocator.allocate(200 * 1024);

    allocator.deallocate(b);

    // Best-fit reuses the exact hole rather than carving another block.
    void* b2 = allocator.allocate(200 * 1024);
    CHECK(b2 == b);

    allocator.deallocate(a);
    allocator.deallocate(b2);
    allocator.deallocate(c);

    // Bidirectional coalescing restores the whole segment as one free block.
    AllocatorStats before = allocator.stats();
    CHECK(before.active_bytes == 0U);
    void* whole = allocator.allocate(700 * 1024);
    CHECK(whole == a);
    allocator.deallocate(whole);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_record_stream_limbo_lifecycle() {
    MockBackend backend;
    CachingAllocator allocator(backend, test_config());

    const Stream compute{1};
    const Stream comm{2};

    void* tensor = allocator.allocate(300 * 1024, compute);
    allocator.record_stream(tensor, comm);

    allocator.deallocate(tensor);

    // The block is parked in limbo: it must not be handed out again while the
    // comm-stream event is still pending.
    AllocatorStats limbo_stats = allocator.stats();
    CHECK(limbo_stats.limbo_block_count == 1U);
    CHECK(limbo_stats.limbo_bytes == 300U * 1024U);
    CHECK(limbo_stats.active_bytes == 0U);

    void* replacement = allocator.allocate(300 * 1024, compute);
    CHECK(replacement != tensor);

    // Still pending -> event processing changes nothing.
    CHECK(allocator.process_events() == 0U);
    CHECK(allocator.stats().limbo_block_count == 1U);

    backend.complete_stream(comm);
    CHECK(allocator.process_events() == 300U * 1024U);
    AllocatorStats drained = allocator.stats();
    CHECK(drained.limbo_block_count == 0U);
    CHECK(drained.limbo_bytes == 0U);

    allocator.deallocate(replacement);

    // The drained block is back in the free ordered set and is best-fit
    // reusable at its original address.
    void* recycled = allocator.allocate(300 * 1024, compute);
    CHECK(recycled == tensor);
    allocator.deallocate(recycled);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_record_stream_multiple_external_streams() {
    MockBackend backend;
    CachingAllocator allocator(backend, test_config());

    const Stream owner{1};
    const Stream comm_a{2};
    const Stream comm_b{3};

    void* ptr = allocator.allocate(256 * 1024, owner);
    allocator.record_stream(ptr, comm_a);
    allocator.record_stream(ptr, comm_b);
    allocator.record_stream(ptr, comm_a);  // duplicate registration is ignored

    allocator.deallocate(ptr);
    CHECK(allocator.stats().limbo_block_count == 1U);

    backend.complete_stream(comm_a);
    CHECK(allocator.process_events() == 0U);
    CHECK(allocator.stats().limbo_block_count == 1U);

    backend.complete_stream(comm_b);
    CHECK(allocator.process_events() > 0U);
    CHECK(allocator.stats().limbo_block_count == 0U);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_limbo_blocks_defend_segments_from_empty_cache() {
    MockBackend backend;
    CachingAllocator allocator(backend, test_config());

    const Stream compute{1};
    const Stream comm{2};

    void* ptr = allocator.allocate(400 * 1024, compute);
    allocator.record_stream(ptr, comm);
    allocator.deallocate(ptr);

    std::size_t reserved = allocator.stats().reserved_bytes;
    CHECK(allocator.empty_cache() == 0U);
    CHECK(allocator.stats().reserved_bytes == reserved);

    backend.complete_stream(comm);
    allocator.process_events();
    CHECK(allocator.empty_cache() == reserved);
    CHECK(backend.bytes_in_use() == 0U);
}

void test_multistream_concurrent_anti_overwrite() {
    MockBackend backend;
    AllocatorConfig config = test_config();
    config.min_segment = 512 * 1024;
    CachingAllocator allocator(backend, config);

    constexpr int kThreads = 4;
    constexpr int kRounds = 200;

    struct Barrier {
        std::mutex mutex;
        std::condition_variable condition;
        std::size_t generation = 0;
        std::size_t count = 0;

        void arrive_and_wait(std::size_t participants) {
            std::unique_lock<std::mutex> lock(mutex);
            std::size_t phase = generation;
            if (++count == participants) {
                count = 0;
                ++generation;
                condition.notify_all();
            } else {
                condition.wait(lock, [&] { return generation != phase; });
            }
        }
    } barrier;

    std::atomic<bool> failure{false};
    std::mutex registry_mutex;
    RangeRegistry registry;

    auto worker = [&](int index) {
        Stream own{static_cast<int64_t>(index + 1)};
        Stream next{static_cast<int64_t>((index + 1) % kThreads + 1)};
        std::vector<std::pair<void*, std::size_t>> held;

        for (int round = 0; round < kRounds; ++round) {
            barrier.arrive_and_wait(kThreads);

            std::size_t size =
                static_cast<std::size_t>(((round + index) % 8) + 1) * 32U * 1024U;
            void* ptr = allocator.allocate(size, own);
            if (ptr == nullptr) {
                failure.store(true);
                return;
            }

            {
                std::lock_guard<std::mutex> lock(registry_mutex);
                registry.add(static_cast<char*>(ptr),
                             (size + 511U) & ~(static_cast<std::size_t>(511U)));
            }

            // Alternate streams consume the tensor before its owner frees it.
            allocator.record_stream(ptr, next);
            held.emplace_back(ptr, size);

            if (held.size() >= 6U) {
                auto [old_ptr, old_size] = held.front();
                held.erase(held.begin());
                allocator.deallocate(old_ptr);
                {
                    std::lock_guard<std::mutex> lock(registry_mutex);
                    registry.remove(static_cast<char*>(old_ptr));
                }
                backend.complete_stream(next);
                allocator.process_events();
            }
        }

        for (auto [old_ptr, old_size] : held) {
            (void)old_size;
            allocator.deallocate(old_ptr);
            std::lock_guard<std::mutex> lock(registry_mutex);
            registry.remove(static_cast<char*>(old_ptr));
        }
        backend.complete_all();
        allocator.process_events();
    };

    std::vector<std::thread> threads;
    for (int index = 0; index < kThreads; ++index) {
        threads.emplace_back(worker, index);
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    CHECK(!failure.load());
    CHECK(allocator.stats().active_bytes == 0U);
    CHECK(allocator.stats().limbo_block_count == 0U);
    CHECK(registry.empty());

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
    CHECK(backend.live_allocations() == 0U);
}

void test_random_allocations_no_leak_no_overlap() {
    MockBackend backend;
    AllocatorConfig config = test_config();
    config.min_segment = 256 * 1024;
    config.max_grown_segment = 2 * MB;
    CachingAllocator allocator(backend, config);

    RangeRegistry registry;
    struct Live {
        void* ptr;
        std::size_t size;
    };
    std::vector<Live> live;

    std::mt19937 rng(0xC5A110C7U);
    std::uniform_int_distribution<unsigned> size_pick(1U, 4000U);
    std::uniform_int_distribution<unsigned> coin(0U, 1U);
    std::uniform_int_distribution<int> stream_pick(0, 3);

    constexpr int kOperations = 12000;
    for (int operation = 0; operation < kOperations; ++operation) {
        bool allocate_more =
            live.empty() || (live.size() < 256U && coin(rng) == 0U);

        if (allocate_more) {
            std::size_t requested =
                static_cast<std::size_t>(size_pick(rng)) * 128U;
            Stream stream{static_cast<int64_t>(stream_pick(rng))};
            void* ptr = allocator.allocate(requested, stream);
            CHECK(ptr != nullptr);
            std::size_t aligned =
                (requested + 511U) & ~(static_cast<std::size_t>(511U));
            registry.add(static_cast<char*>(ptr), aligned);
            live.push_back({ptr, aligned});
        } else {
            std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1U);
            std::size_t index = pick(rng);
            Live victim = live[index];
            live[index] = live.back();
            live.pop_back();

            if (coin(rng) != 0U) {
                Stream external{static_cast<int64_t>(stream_pick(rng) + 10)};
                allocator.record_stream(victim.ptr, external);
                allocator.deallocate(victim.ptr);
                backend.complete_stream(external);
                allocator.process_events();
            } else {
                allocator.deallocate(victim.ptr);
            }
            registry.remove(static_cast<char*>(victim.ptr));
        }
    }

    while (!live.empty()) {
        Live victim = live.back();
        live.pop_back();
        allocator.deallocate(victim.ptr);
        registry.remove(static_cast<char*>(victim.ptr));
    }
    backend.complete_all();
    allocator.process_events();

    CHECK(registry.empty());
    CHECK(allocator.stats().active_bytes == 0U);
    CHECK(allocator.stats().limbo_block_count == 0U);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
    CHECK(backend.live_allocations() == 0U);
}

void test_segments_never_merge_across_boundary() {
    MockBackend backend;
    CachingAllocator allocator(backend, test_config());

    // Force two distinct segments to coexist by exhausting the first one.
    void* first = allocator.allocate(700 * 1024, Stream{7});
    void* second = allocator.allocate(700 * 1024, Stream{7});
    CHECK(allocator.stats().segment_count >= 2U);

    // Freeing the first block inside segment A and the block in segment B can
    // never stitch them into one block: re-allocating a size that exceeds each
    // individual segment headroom must create/reuse within a single segment
    // instead of returning a range spanning both.
    allocator.deallocate(first);
    allocator.deallocate(second);

    void* big = allocator.allocate(2 * MB);
    AllocatorStats after = allocator.stats();
    CHECK(after.active_bytes == 2 * MB);
    CHECK(backend.bytes_in_use() == after.reserved_bytes);
    allocator.deallocate(big);

    // Cross-stream guard: blocks owned by different streams never coalesce.
    void* stream_a = allocator.allocate(300U * 1024U, Stream{11});
    void* stream_b = allocator.allocate(300U * 1024U, Stream{12});
    CHECK(stream_a != stream_b);
    allocator.deallocate(stream_a);
    allocator.deallocate(stream_b);

    // Each stream gets its own free block; a 600 KiB request on one stream
    // cannot consume the other stream's block.
    void* only_a = allocator.allocate(600U * 1024U, Stream{11});
    CHECK(only_a != nullptr);
    allocator.deallocate(only_a);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

void test_large_pool_routing() {
    MockBackend backend;
    CachingAllocator allocator(backend, test_config());

    void* small = allocator.allocate(1 * MB);
    void* large = allocator.allocate(5 * MB);
    CHECK(small != nullptr);
    CHECK(large != nullptr);
    CHECK(allocator.stats().reserved_bytes >= 6 * MB);

    allocator.deallocate(small);
    allocator.deallocate(large);
    CHECK(allocator.stats().active_bytes == 0U);

    allocator.empty_cache();
    CHECK(backend.bytes_in_use() == 0U);
}

}  // namespace

using TestFn = void (*)();

struct TestCase {
    const char* name;
    TestFn fn;
};

int main() {
    const TestCase tests[] = {
        {"basic_allocate_and_align", test_basic_allocate_and_align},
        {"best_fit_split_and_coalesce", test_best_fit_split_and_coalesce},
        {"segments_never_merge_across_boundary",
         test_segments_never_merge_across_boundary},
        {"large_pool_routing", test_large_pool_routing},
        {"record_stream_limbo_lifecycle",
         test_record_stream_limbo_lifecycle},
        {"record_stream_multiple_external_streams",
         test_record_stream_multiple_external_streams},
        {"limbo_blocks_defend_segments_from_empty_cache",
         test_limbo_blocks_defend_segments_from_empty_cache},
        {"multistream_concurrent_anti_overwrite",
         test_multistream_concurrent_anti_overwrite},
        {"random_allocations_no_leak_no_overlap",
         test_random_allocations_no_leak_no_overlap},
        {"max_split_size_preserves_oversized_blocks",
         test_max_split_size_preserves_oversized_blocks},
        {"max_split_disabled_splits_in_place",
         test_max_split_disabled_splits_in_place},
        {"max_split_large_pool_path", test_max_split_large_pool_path},
        {"oom_recovery_via_event_drain", test_oom_recovery_via_event_drain},
        {"oom_recovery_via_empty_cache", test_oom_recovery_via_empty_cache},
        {"oom_raises_after_fallback_exhausted",
         test_oom_raises_after_fallback_exhausted},
        {"stats_fragmentation_and_logging",
         test_stats_fragmentation_and_logging},
        {"invalid_pointer_usage_rejected",
         test_invalid_pointer_usage_rejected},
    };

    for (const TestCase& test : tests) {
        int failures_before = g_failures;
        try {
            test.fn();
        } catch (const std::exception& exception) {
            ++g_failures;
            std::cerr << "UNCAUGHT exception in " << test.name << ": "
                      << exception.what() << '\n';
        }
        if (g_failures == failures_before) {
            std::cout << "[ PASS ] " << test.name << '\n';
        } else {
            std::cout << "[ FAIL ] " << test.name << '\n';
        }
    }

    std::cout << g_checks << " checks, " << g_failures << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
