#pragma once

#include <cstdint>
#include <vector>

#include "hammer2/diff.hpp"
#include "hammer2/freemap.hpp"
#include "hammer2/superblock.hpp"
#include "hammer2/tree.hpp"

namespace hammer2 {

class Hammer2Volume {
public:
    explicit Hammer2Volume(IBlockDevice& device);

    BlockRef format(const std::vector<KeyValue>& entries);
    PutResult update(Key key, Value value);
    SuperBlock checkpoint();
    ReclaimReport reclaim_active_roots();
    std::vector<std::uint64_t> active_referenced_offsets() const;

    MerkleTree& tree() noexcept { return tree_; }
    const MerkleTree& tree() const noexcept { return tree_; }
    Freemap& freemap() noexcept { return freemap_; }
    const Freemap& freemap() const noexcept { return freemap_; }
    BlockStore& store() noexcept { return store_; }
    SuperBlockRing& superblocks() noexcept { return ring_; }
    const SuperBlockRing& superblocks() const noexcept { return ring_; }
    const ReclaimReport& last_reclaim() const noexcept { return last_reclaim_; }

private:
    IBlockDevice& device_;
    Freemap freemap_;
    BlockStore store_;
    MerkleTree tree_;
    SuperBlockRing ring_;
    ReclaimReport last_reclaim_;
};

} // namespace hammer2
