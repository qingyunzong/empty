#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "hammer2/blockref.hpp"
#include "hammer2/device.hpp"

namespace hammer2 {

inline constexpr std::uint32_t kSuperBlockMagic = 0x42563248U; // "H2VB" in little endian.
inline constexpr std::uint32_t kSuperBlockVersion = 1U;
inline constexpr std::uint32_t kSuperBlockEncodedBytes = 4096U;
inline constexpr std::size_t kSuperBlockChecksumOffset = 176U;
inline constexpr std::size_t kSuperBlockChecksumSize = 32U;

struct SuperBlock {
    std::uint32_t magic = kSuperBlockMagic;
    std::uint32_t version = kSuperBlockVersion;
    std::uint64_t sequence = 0;
    std::uint64_t mirror_tid = 0;
    std::uint32_t slot = 0;
    std::uint32_t flags = 0;
    BlockRef root;
    std::array<std::uint8_t, 16> volume_uuid{};
    Sha256Digest checksum{};

    std::array<std::uint8_t, kSuperBlockEncodedBytes> encode() const;
    static bool decode(const std::array<std::uint8_t, kSuperBlockEncodedBytes>& bytes,
                       SuperBlock& output);
};

struct SlotStatus {
    std::uint32_t slot = 0;
    bool readable = false;
    bool valid = false;
    SuperBlock block;
};

class SuperBlockRing {
public:
    explicit SuperBlockRing(IBlockDevice& device);

    std::array<SlotStatus, kSuperBlockSlotCount> scan() const;
    bool read_slot(std::uint32_t slot, SuperBlock& output) const;
    void write_slot(std::uint32_t slot, const SuperBlock& superblock);
    SuperBlock commit(const BlockRef& root, std::uint64_t mirror_tid);
    SuperBlock load_best() const;
    std::uint32_t select_oldest_slot() const;
    std::uint64_t next_sequence() const noexcept { return next_sequence_; }

private:
    IBlockDevice& device_;
    std::uint64_t next_sequence_ = 1;
};

} // namespace hammer2
