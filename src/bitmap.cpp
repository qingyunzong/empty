#include "drbdal/bitmap.hpp"

#include "drbdal/types.hpp"

#include <algorithm>

namespace drbdal {
namespace {

uint64_t popcount64(uint64_t value) {
#if defined(__GNUC__)
    return static_cast<uint64_t>(__builtin_popcountll(value));
#else
    uint64_t count = 0;
    while (value != 0u) {
        value &= value - 1u;
        ++count;
    }
    return count;
#endif
}

}  // namespace

OutOfSyncBitmap::OutOfSyncBitmap(uint64_t block_count)
    : block_count_(block_count),
      words_((block_count + 63u) / 64u, 0u) {}

uint64_t OutOfSyncBitmap::blockCount() const noexcept {
    return block_count_;
}

void OutOfSyncBitmap::mark(BlockId block) {
    if (block >= block_count_) {
        throw AlError(AlStatus::InvalidArgument, "bitmap block out of range");
    }
    words_[block / 64u] |= (uint64_t{1} << static_cast<uint64_t>(block % 64u));
}

void OutOfSyncBitmap::clear(BlockId block) {
    if (block >= block_count_) {
        throw AlError(AlStatus::InvalidArgument, "bitmap block out of range");
    }
    words_[block / 64u] &= ~(uint64_t{1} << static_cast<uint64_t>(block % 64u));
}

bool OutOfSyncBitmap::isDirty(BlockId block) const {
    if (block >= block_count_) {
        throw AlError(AlStatus::InvalidArgument, "bitmap block out of range");
    }
    return (words_[block / 64u] &
            (uint64_t{1} << static_cast<uint64_t>(block % 64u))) != 0u;
}

void OutOfSyncBitmap::markRange(BlockId first_block, uint64_t count) {
    if (count == 0u || first_block >= block_count_) {
        return;
    }
    uint64_t end = first_block + count;
    if (end < first_block || end > block_count_) {
        end = block_count_;
    }
    for (BlockId block = first_block; block < end; ++block) {
        words_[block / 64u] |=
            (uint64_t{1} << static_cast<uint64_t>(block % 64u));
    }
}

void OutOfSyncBitmap::markExtent(ExtentId extent) {
    markRange(extent * static_cast<uint64_t>(kExtentBlocks),
              static_cast<uint64_t>(kExtentBlocks));
}

void OutOfSyncBitmap::merge(const OutOfSyncBitmap& other) {
    if (other.words_.size() != words_.size() ||
        other.block_count_ != block_count_) {
        throw AlError(AlStatus::InvalidArgument, "bitmap size mismatch on merge");
    }
    for (std::size_t i = 0; i < words_.size(); ++i) {
        words_[i] |= other.words_[i];
    }
}

uint64_t OutOfSyncBitmap::dirtyCount() const noexcept {
    uint64_t count = 0;
    for (uint64_t word : words_) {
        count += popcount64(word);
    }
    return std::min(count, block_count_);
}

bool OutOfSyncBitmap::allClean() const noexcept {
    return dirtyCount() == 0u;
}

const std::vector<uint64_t>& OutOfSyncBitmap::words() const noexcept {
    return words_;
}

}  // namespace drbdal
