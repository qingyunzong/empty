#pragma once

#include <cstdint>
#include <set>
#include <vector>

#include "lsfs/block_device.hpp"

namespace lsfs {

// Simple bitmap allocator over the simulated block device.  On mount the
// bitmap is rebuilt from the set of blocks reachable through metadata pairs
// and CTZ data chains, so blocks orphaned by a torn split/commit are
// automatically reclaimed.
class BlockAllocator {
public:
    BlockAllocator() = default;
    explicit BlockAllocator(std::uint32_t blockCount)
        : used_(blockCount, 0), block_count_(blockCount) {}

    void reset(std::uint32_t blockCount, const std::set<std::uint32_t>& reachable) {
        block_count_ = blockCount;
        used_.assign(blockCount, 0);
        for (std::uint32_t b : reachable) {
            if (b < blockCount) used_[b] = 1;
        }
    }

    int allocate(std::uint32_t& block) {
        for (std::uint32_t b = 0; b < block_count_; ++b) {
            if (!used_[b]) {
                used_[b] = 1;
                block = b;
                return LSFS_OK;
            }
        }
        return LSFS_E_NOSPC;
    }

    void free(std::uint32_t block) {
        if (block < block_count_) used_[block] = 0;
    }

    bool isUsed(std::uint32_t block) const {
        return block < block_count_ && used_[block] != 0;
    }

    std::uint32_t usedCount() const {
        std::uint32_t count = 0;
        for (std::uint8_t flag : used_) count += flag;
        return count;
    }

    std::uint32_t freeCount() const { return block_count_ - usedCount(); }
    std::uint32_t blockCount() const { return block_count_; }

    std::set<std::uint32_t> usedBlockSet() const {
        std::set<std::uint32_t> result;
        for (std::uint32_t b = 0; b < block_count_; ++b) {
            if (used_[b]) result.insert(b);
        }
        return result;
    }

private:
    std::vector<std::uint8_t> used_;
    std::uint32_t block_count_ = 0;
};

}  // namespace lsfs
