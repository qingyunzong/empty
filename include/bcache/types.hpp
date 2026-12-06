#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>

namespace bcache {

using BucketId = uint32_t;
using Lba = uint64_t;
using ByteOffset = uint64_t;

inline constexpr BucketId kInvalidBucket = std::numeric_limits<BucketId>::max();
inline constexpr uint64_t kDefaultLbaSizeBytes = 4096ULL;
inline constexpr uint32_t kDefaultBucketSizeBytes = 512U * 1024U;
inline constexpr uint16_t kMaximumPriority = std::numeric_limits<uint16_t>::max();

class BcacheError : public std::runtime_error {
public:
    explicit BcacheError(const std::string& message) : std::runtime_error(message) {}
};

struct LbaRange {
    Lba start = 0;
    uint64_t count = 0;

    uint64_t end() const noexcept {
        return start + count;
    }

    uint64_t byte_size(uint64_t lba_size_bytes) const noexcept {
        return count * lba_size_bytes;
    }
};

struct EngineConfig {
    uint32_t bucket_count = 16;
    uint32_t bucket_size_bytes = kDefaultBucketSizeBytes;
    uint64_t lba_size_bytes = kDefaultLbaSizeBytes;
    double writeback_percent = 10.0;
    uint16_t generation_wrap_margin = 8;
};

struct FlushResult {
    uint64_t requested_bytes = 0;
    uint64_t written_bytes = 0;
    uint64_t ranges = 0;
    uint64_t blocks = 0;
};

} // namespace bcache
