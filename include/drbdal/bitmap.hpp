#pragma once

#include <cstdint>
#include <vector>

#include "drbdal/types.hpp"

namespace drbdal {

// Per-4-KiB-block out-of-sync bitmap. A set bit means "needs resync".
class OutOfSyncBitmap {
public:
    explicit OutOfSyncBitmap(uint64_t block_count);

    uint64_t blockCount() const noexcept;

    void mark(BlockId block);
    void clear(BlockId block);
    bool isDirty(BlockId block) const;

    // Marks every 4 KiB block covered by [first_block, first_block + count).
    // Ranges extending past the device end are clamped.
    void markRange(BlockId first_block, uint64_t count);

    // Marks the full 4 MiB extent (1024 consecutive 4 KiB blocks).
    void markExtent(ExtentId extent);

    // Bulk merge: OR in another bitmap (must have identical size).
    void merge(const OutOfSyncBitmap& other);

    uint64_t dirtyCount() const noexcept;
    bool allClean() const noexcept;

    const std::vector<uint64_t>& words() const noexcept;

private:
    uint64_t block_count_;
    std::vector<uint64_t> words_;
};

}  // namespace drbdal
