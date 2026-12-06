#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <ostream>
#include <set>
#include <stdexcept>
#include <string>

#include "csalloc/device_backend.h"

namespace csalloc {

constexpr std::size_t kMB = 1024U * 1024U;

// Raised when no segment could be obtained after the full OOM fallback chain
// (drain completed cross-stream events, emptyCache, retry).
class OutOfMemoryError : public std::runtime_error {
public:
    explicit OutOfMemoryError(const std::string& message) : std::runtime_error(message) {}
};

struct AllocatorConfig {
    // Requests smaller than this are served from the small pool; larger ones
    // go to the large pool (mirrors PyTorch's kSmallSize).
    std::size_t small_size = 2 * kMB;

    // Granularity of every block inside a segment.
    std::size_t alignment = 512;

    // First small-pool segment size. Small segments grow by doubling.
    std::size_t min_segment = 2 * kMB;

    // Upper bound for the doubling growth of small-pool segments.
    std::size_t max_grown_segment = 20 * kMB;

    // A free block is only split when the leftover is at most this many bytes.
    // 0 disables the constraint and always permits splitting.
    std::size_t max_split_size = 0;

    static AllocatorConfig with_max_split_mb(double mb) {
        AllocatorConfig config;
        config.max_split_size = static_cast<std::size_t>(mb * static_cast<double>(kMB));
        return config;
    }
};

struct AllocatorStats {
    std::size_t active_bytes = 0;      // bytes handed out (limbo excluded)
    std::size_t reserved_bytes = 0;    // bytes currently held in segments
    std::size_t limbo_bytes = 0;       // bytes freed but waiting on events
    std::size_t segment_count = 0;
    std::size_t limbo_block_count = 0;

    // Fraction of reserved memory that is not currently in use, in [0, 1].
    // Reserved but idle memory plus limbo memory count as fragmentation.
    double fragmentation_ratio() const {
        if (reserved_bytes == 0) {
            return 0.0;
        }
        return static_cast<double>(reserved_bytes - active_bytes) /
               static_cast<double>(reserved_bytes);
    }
};

// C++17, dependency-free segmented caching allocator modelled on
// PyTorch's CUDACachingAllocator:
//
//   * two pools (small / large) split by AllocatorConfig::small_size
//   * best-fit carving inside segments with bidirectional neighbour coalescing
//   * record_stream() cross-stream lifetime protection through a limbo set and
//     per-stream completion events
//   * OOM self-rescue: drain completed events -> release idle segments -> retry
//
// All public operations are thread-safe.
class CachingAllocator {
public:
    explicit CachingAllocator(DeviceBackend& backend,
                              AllocatorConfig config = AllocatorConfig{},
                              std::ostream* logger = nullptr);
    ~CachingAllocator();

    CachingAllocator(const CachingAllocator&) = delete;
    CachingAllocator& operator=(const CachingAllocator&) = delete;
    CachingAllocator(CachingAllocator&&) = delete;
    CachingAllocator& operator=(CachingAllocator&&) = delete;

    // Obtain `bytes` for work running on `stream`. Returns nullptr for size 0.
    void* allocate(std::size_t bytes, Stream stream = Stream{0});

    // Return a pointer previously produced by allocate(). The owning stream is
    // remembered by the allocator; cross-stream users must call record_stream.
    void deallocate(void* ptr);

    // Declare that the memory backing `ptr`, allocated on another stream, is
    // also used by `stream`. On deallocate the block is kept in limbo until
    // the event recorded for every external stream has completed.
    void record_stream(void* ptr, Stream stream);

    // Re-evaluate limbo events; blocks whose events all completed return to the
    // free ordered set and are coalesced with their neighbours.
    std::size_t process_events();

    // Release every segment that contains neither allocated nor limbo blocks.
    std::size_t empty_cache();

    AllocatorStats stats() const;
    std::string stats_string() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace csalloc
