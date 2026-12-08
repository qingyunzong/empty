#pragma once

#include <cstdint>

#include "lsfs/block_device.hpp"

namespace lsfs::ctz {

// Count trailing zero bits of a positive 32-bit ordinal (CTZ instruction
// equivalent).  Compile-time friendly.
constexpr int ctz32(std::uint32_t n) {
    int count = 0;
    while (n != 0 && (n & 1u) == 0) {
        n >>= 1;
        ++count;
    }
    return count;
}

// Block ordinal n > 0 stores ctz(n) + 1 predecessor pointers.
constexpr std::uint32_t pointerCount(std::uint32_t n) {
    return n == 0 ? 0u : static_cast<std::uint32_t>(ctz32(n)) + 1u;
}

// Pointer j (0-based, j = 0..ctz(n)) of block n points to ordinal
// n - 2^j, i.e. n-1, n-2, n-4, ..., n-2^ctz(n).
constexpr std::uint32_t targetOrdinal(std::uint32_t n, std::uint32_t j) {
    return n - (1u << j);
}

// Header bytes of a data block: the pointer array sits at offset 0.
constexpr std::uint32_t headerBytes(std::uint32_t n) {
    return 4u * pointerCount(n);
}

// Usable data bytes inside ordinal block n (pointers precede the data).
constexpr std::uint32_t dataCapacity(std::uint32_t n, std::uint32_t blockSize) {
    return blockSize - headerBytes(n);
}

constexpr std::uint32_t popcount32(std::uint32_t x) {
    std::uint32_t count = 0;
    while (x != 0) {
        x &= x - 1;
        ++count;
    }
    return count;
}

// Cumulative logical data bytes contributed by ordinals [0, k):
//   B(k) = sum_{i=0}^{k-1} capacity(i)
// Using sum_{i=1}^{m} ctz(i) = m - popcount(m).
constexpr std::uint64_t cumulativeDataBytes(std::uint32_t k,
                                            std::uint32_t blockSize) {
    if (k == 0) return 0;
    const std::uint32_t m = k - 1;
    const std::uint64_t pointerWords =
        2ULL * m - static_cast<std::uint64_t>(popcount32(m));
    return static_cast<std::uint64_t>(k) * blockSize - 4ULL * pointerWords;
}

// Ordinal whose data region contains logical byte offset `off`, for a chain
// whose highest ordinal is `maxOrdinal` (off < B(maxOrdinal+1)).
// Pure arithmetic, O(log N).
inline std::uint32_t ordinalForOffset(std::uint64_t off,
                                      std::uint32_t blockSize,
                                      std::uint32_t maxOrdinal) {
    std::uint32_t lo = 0;
    std::uint32_t hi = maxOrdinal + 1;  // exclusive bound
    while (lo < hi) {
        const std::uint32_t mid = lo + (hi - lo) / 2;
        if (cumulativeDataBytes(mid + 1, blockSize) > off) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return lo <= maxOrdinal ? lo : maxOrdinal;
}

struct LocateResult {
    std::uint32_t physical = 0;
    std::uint32_t steps = 0;
};

// Follow the backwards CTZ skip list from the chain head (ordinal
// headOrdinal, physical block headBlock) until reaching `target` ordinal.
// Each hop reads the current block's pointer array and takes the longest
// skip whose target ordinal is still >= target.  O(log N) hops.
inline int locateOrdinal(BlockDevice& dev, std::uint32_t headBlock,
                         std::uint32_t headOrdinal, std::uint32_t target,
                         LocateResult& out) {
    std::uint32_t cur = headOrdinal;
    std::uint32_t physical = headBlock;
    std::uint32_t steps = 0;

    while (cur > target) {
        const std::uint32_t count = pointerCount(cur);
        std::uint8_t header[64];
        const std::uint32_t headerLen = 4u * count;
        if (headerLen > sizeof(header)) return LSFS_E_INVAL;
        int rc = dev.read(physical, 0, header, headerLen);
        if (rc != LSFS_OK) return rc;

        int chosen = -1;
        for (int j = static_cast<int>(count) - 1; j >= 0; --j) {
            const std::uint32_t t = targetOrdinal(cur, static_cast<std::uint32_t>(j));
            if (t >= target) {
                chosen = j;
                break;
            }
        }
        if (chosen < 0) return LSFS_E_CORRUPT;

        const std::uint32_t nextPhysical =
            getU32(header + 4u * static_cast<std::uint32_t>(chosen));
        cur = targetOrdinal(cur, static_cast<std::uint32_t>(chosen));
        physical = nextPhysical;
        ++steps;
    }

    out.physical = physical;
    out.steps = steps;
    return LSFS_OK;
}

struct ByteLocate {
    std::uint32_t ordinal = 0;
    std::uint32_t physical = 0;
    std::uint32_t physicalOffset = 0;
    std::uint32_t steps = 0;
};

// Map a logical file byte offset to (physical block, byte offset inside that
// block).  The ordinal is found from the CTZ capacity formula and the physical
// block is resolved through the CTZ skip links.
inline int locateByte(BlockDevice& dev, std::uint32_t headBlock,
                      std::uint32_t headOrdinal, std::uint64_t off,
                      std::uint32_t blockSize, ByteLocate& out) {
    const std::uint32_t ordinal =
        ordinalForOffset(off, blockSize, headOrdinal);
    LocateResult located;
    int rc = locateOrdinal(dev, headBlock, headOrdinal, ordinal, located);
    if (rc != LSFS_OK) return rc;

    const std::uint64_t regionStart = cumulativeDataBytes(ordinal, blockSize);
    const std::uint32_t inData =
        static_cast<std::uint32_t>(off - regionStart);
    out.ordinal = ordinal;
    out.physical = located.physical;
    out.physicalOffset = headerBytes(ordinal) + inData;
    out.steps = located.steps;
    return LSFS_OK;
}

// Resolve the physical block of every ordinal 0..headOrdinal.
inline int resolveAllOrdinals(BlockDevice& dev, std::uint32_t headBlock,
                              std::uint32_t headOrdinal,
                              std::vector<std::uint32_t>& physicalByOrdinal) {
    physicalByOrdinal.assign(headOrdinal + 1, 0);
    for (std::uint32_t n = 0; n <= headOrdinal; ++n) {
        LocateResult located;
        int rc = locateOrdinal(dev, headBlock, headOrdinal, n, located);
        if (rc != LSFS_OK) return rc;
        physicalByOrdinal[n] = located.physical;
    }
    return LSFS_OK;
}

}  // namespace lsfs::ctz
