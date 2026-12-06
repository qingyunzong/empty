#include "hammer2/volume.hpp"

#include <algorithm>

namespace hammer2 {

Hammer2Volume::Hammer2Volume(IBlockDevice& device)
    : device_(device),
      freemap_(device.capacity()),
      store_(device),
      tree_(store_, freemap_, 1),
      ring_(device) {}

BlockRef Hammer2Volume::format(const std::vector<KeyValue>& entries) {
    const BlockRef root = tree_.build(entries);
    ring_.commit(root, tree_.current_tid());
    return root;
}

PutResult Hammer2Volume::update(Key key, Value value) {
    PutResult result = tree_.put(key, value);
    for (const BlockRef& old_block : result.replaced) {
        freemap_.mark_free_pending(old_block.offset,
                                   old_block.radix,
                                   result.tid,
                                   ring_.next_sequence());
    }
    return result;
}

SuperBlock Hammer2Volume::checkpoint() {
    const SuperBlock superblock = ring_.commit(tree_.root(), tree_.current_tid());
    last_reclaim_ = reclaim_active_roots();
    return superblock;
}

ReclaimReport Hammer2Volume::reclaim_active_roots() {
    const std::vector<std::uint64_t> referenced = active_referenced_offsets();
    last_reclaim_ = freemap_.reclaim_unreferenced(referenced);
    return last_reclaim_;
}

std::vector<std::uint64_t> Hammer2Volume::active_referenced_offsets() const {
    std::vector<std::uint64_t> referenced;
    const std::array<SlotStatus, kSuperBlockSlotCount> slots = ring_.scan();
    for (const SlotStatus& slot : slots) {
        if (!slot.valid) {
            continue;
        }
        std::vector<std::uint64_t> offsets =
            tree_.collect_referenced_offsets(slot.block.root);
        referenced.insert(referenced.end(), offsets.begin(), offsets.end());
    }
    std::sort(referenced.begin(), referenced.end());
    referenced.erase(std::unique(referenced.begin(), referenced.end()), referenced.end());
    return referenced;
}

} // namespace hammer2
