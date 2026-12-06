#include "hammer2/superblock.hpp"

#include <algorithm>
#include <cstring>

#include "hammer2/error.hpp"

namespace hammer2 {

std::array<std::uint8_t, kSuperBlockEncodedBytes> SuperBlock::encode() const {
    std::array<std::uint8_t, kSuperBlockEncodedBytes> bytes{};
    BlockRef::write_le_u32(bytes.data() + 0, magic);
    BlockRef::write_le_u32(bytes.data() + 4, version);
    BlockRef::write_le_u64(bytes.data() + 8, sequence);
    BlockRef::write_le_u64(bytes.data() + 16, mirror_tid);
    BlockRef::write_le_u32(bytes.data() + 24, slot);
    BlockRef::write_le_u32(bytes.data() + 28, flags);

    const std::array<std::uint8_t, kBlockRefBytes> root_bytes = root.encode();
    std::memcpy(bytes.data() + 32, root_bytes.data(), kBlockRefBytes);
    std::memcpy(bytes.data() + 160, volume_uuid.data(), volume_uuid.size());

    const Sha256Digest digest = sha256(bytes.data(), kSuperBlockChecksumOffset);
    std::memcpy(bytes.data() + kSuperBlockChecksumOffset, digest.data(), digest.size());
    return bytes;
}

bool SuperBlock::decode(const std::array<std::uint8_t, kSuperBlockEncodedBytes>& bytes,
                        SuperBlock& output) {
    if (BlockRef::read_le_u32(bytes.data() + 0) != kSuperBlockMagic) {
        return false;
    }
    if (BlockRef::read_le_u32(bytes.data() + 4) != kSuperBlockVersion) {
        return false;
    }

    output.magic = kSuperBlockMagic;
    output.version = kSuperBlockVersion;
    output.sequence = BlockRef::read_le_u64(bytes.data() + 8);
    output.mirror_tid = BlockRef::read_le_u64(bytes.data() + 16);
    output.slot = BlockRef::read_le_u32(bytes.data() + 24);
    output.flags = BlockRef::read_le_u32(bytes.data() + 28);

    std::array<std::uint8_t, kBlockRefBytes> root_bytes{};
    std::memcpy(root_bytes.data(), bytes.data() + 32, kBlockRefBytes);
    output.root = BlockRef::decode(root_bytes);
    std::memcpy(output.volume_uuid.data(), bytes.data() + 160, output.volume_uuid.size());
    std::memcpy(output.checksum.data(), bytes.data() + kSuperBlockChecksumOffset,
                output.checksum.size());

    const Sha256Digest expected = sha256(bytes.data(), kSuperBlockChecksumOffset);
    return constant_time_equal(expected, output.checksum);
}

SuperBlockRing::SuperBlockRing(IBlockDevice& device) : device_(device) {
    const std::array<SlotStatus, kSuperBlockSlotCount> statuses = scan();
    std::uint64_t maximum_sequence = 0;
    for (const SlotStatus& status : statuses) {
        if (status.valid && status.block.sequence > maximum_sequence) {
            maximum_sequence = status.block.sequence;
        }
    }
    next_sequence_ = maximum_sequence + 1U;
}

std::array<SlotStatus, kSuperBlockSlotCount> SuperBlockRing::scan() const {
    std::array<SlotStatus, kSuperBlockSlotCount> statuses{};
    for (std::uint32_t slot = 0; slot < kSuperBlockSlotCount; ++slot) {
        statuses[slot].slot = slot;
        statuses[slot].readable = true;
        statuses[slot].valid = read_slot(slot, statuses[slot].block);
    }
    return statuses;
}

bool SuperBlockRing::read_slot(std::uint32_t slot, SuperBlock& output) const {
    if (slot >= kSuperBlockSlotCount) {
        throw Hammer2Error("superblock slot index is out of range");
    }
    const std::uint64_t offset = static_cast<std::uint64_t>(slot) * kSuperBlockSlotStride;
    std::array<std::uint8_t, kSuperBlockEncodedBytes> bytes{};
    device_.read(offset, bytes.data(), bytes.size());
    if (!SuperBlock::decode(bytes, output)) {
        return false;
    }
    return output.slot == slot;
}

void SuperBlockRing::write_slot(std::uint32_t slot, const SuperBlock& superblock) {
    if (slot >= kSuperBlockSlotCount) {
        throw Hammer2Error("superblock slot index is out of range");
    }
    const std::array<std::uint8_t, kSuperBlockEncodedBytes> bytes = superblock.encode();
    const std::uint64_t offset = static_cast<std::uint64_t>(slot) * kSuperBlockSlotStride;
    device_.write(offset, bytes.data(), bytes.size());
    device_.flush();

    SuperBlock verified;
    if (!read_slot(slot, verified) || verified.sequence != superblock.sequence) {
        throw CorruptSuperBlockError("superblock write readback verification failed");
    }
}

SuperBlock SuperBlockRing::commit(const BlockRef& root, std::uint64_t mirror_tid) {
    const std::uint32_t slot = select_oldest_slot();
    SuperBlock superblock;
    superblock.sequence = next_sequence_++;
    superblock.mirror_tid = mirror_tid;
    superblock.slot = slot;
    superblock.root = root;
    superblock.volume_uuid = {'H', '2', 'A', 'M', 'M', 'E', 'R', '2', 0, 0, 0, 0, 0, 0, 0, 0};
    write_slot(slot, superblock);
    return superblock;
}

SuperBlock SuperBlockRing::load_best() const {
    const std::array<SlotStatus, kSuperBlockSlotCount> statuses = scan();
    const SlotStatus* best = nullptr;
    for (const SlotStatus& status : statuses) {
        if (!status.valid) {
            continue;
        }
        if (best == nullptr || status.block.sequence > best->block.sequence) {
            best = &status;
        }
    }
    if (best == nullptr) {
        throw CorruptSuperBlockError("all four HAMMER2 volume header slots are invalid");
    }
    return best->block;
}

std::uint32_t SuperBlockRing::select_oldest_slot() const {
    const std::array<SlotStatus, kSuperBlockSlotCount> statuses = scan();

    for (std::uint32_t slot = 0; slot < kSuperBlockSlotCount; ++slot) {
        if (!statuses[slot].valid) {
            return slot;
        }
    }

    std::uint32_t oldest = 0;
    for (std::uint32_t slot = 1; slot < kSuperBlockSlotCount; ++slot) {
        if (statuses[slot].block.sequence < statuses[oldest].block.sequence) {
            oldest = slot;
        }
    }
    return oldest;
}

} // namespace hammer2
