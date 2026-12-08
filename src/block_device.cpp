#include "lsfs/block_device.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace lsfs {

void putU16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

void putU32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

std::uint16_t getU16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t getU32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

MemoryBlockDevice::MemoryBlockDevice(std::uint32_t blockSize,
                                     std::uint32_t blockCount)
    : block_size_(blockSize), block_count_(blockCount),
      memory_(static_cast<std::size_t>(blockSize) * blockCount, 0xFFu) {}

std::uint8_t* MemoryBlockDevice::blockData(std::uint32_t block) {
    return memory_.data() +
           static_cast<std::size_t>(block) * block_size_;
}

const std::uint8_t* MemoryBlockDevice::blockData(
    std::uint32_t block) const {
    return memory_.data() +
           static_cast<std::size_t>(block) * block_size_;
}

MemoryBlockDevice MemoryBlockDevice::snapshot() const {
    MemoryBlockDevice copy(block_size_, block_count_);
    copy.memory_ = memory_;
    return copy;
}

int MemoryBlockDevice::read(std::uint32_t block, std::uint32_t offset, void* dst,
                            std::uint32_t len) {
    if (block >= block_count_ || offset > block_size_ ||
        len > block_size_ - offset) {
        return LSFS_E_RANGE;
    }
    const std::size_t base = static_cast<std::size_t>(block) * block_size_;
    std::memcpy(dst, memory_.data() + base + offset, len);
    return LSFS_OK;
}

int MemoryBlockDevice::program(std::uint32_t block, std::uint32_t offset,
                               const void* src, std::uint32_t len) {
    if (block >= block_count_ || offset > block_size_ ||
        len > block_size_ - offset) {
        return LSFS_E_RANGE;
    }
    const auto* in = static_cast<const std::uint8_t*>(src);
    std::size_t base = static_cast<std::size_t>(block) * block_size_ + offset;
    // NOR flash: programming only clears bits (1 -> 0).
    for (std::uint32_t i = 0; i < len; ++i) {
        memory_[base + i] &= in[i];
    }
    return LSFS_OK;
}

int MemoryBlockDevice::erase(std::uint32_t block) {
    if (block >= block_count_) {
        return LSFS_E_RANGE;
    }
    std::fill_n(memory_.data() + static_cast<std::size_t>(block) * block_size_,
                block_size_, 0xFFu);
    return LSFS_OK;
}

FaultBlockDevice::FaultBlockDevice(BlockDevice& inner) : inner_(inner) {}

int FaultBlockDevice::read(std::uint32_t block, std::uint32_t offset, void* dst,
                           std::uint32_t len) {
    return inner_.read(block, offset, dst, len);
}

int FaultBlockDevice::erase(std::uint32_t block) {
    return inner_.erase(block);
}

void FaultBlockDevice::armCutAtBytes(std::uint64_t cutBytes) {
    armed_ = true;
    fired_ = false;
    single_call_ = false;
    budget_ = cutBytes;
    window_used_ = 0;
}

void FaultBlockDevice::armSingleCallPrefix(std::uint32_t prefixBytes) {
    armed_ = true;
    fired_ = false;
    single_call_ = true;
    single_prefix_ = prefixBytes;
    window_used_ = 0;
}

void FaultBlockDevice::disarm() {
    armed_ = false;
}

int FaultBlockDevice::program(std::uint32_t block, std::uint32_t offset,
                             const void* src, std::uint32_t len) {
    total_programmed_ += len;

    if (armed_ && !fired_) {
        if (single_call_) {
            const std::uint32_t n = std::min(len, single_prefix_);
            if (n > 0) {
                int rc = inner_.program(block, offset, src, n);
                if (rc != LSFS_OK) return rc;
            }
            if (single_prefix_ < len) {
                fired_ = true;
                armed_ = false;
                throw PowerLoss();
            }
            return LSFS_OK;
        }

        const std::uint64_t remaining =
            budget_ > window_used_ ? budget_ - window_used_ : 0;
        const std::uint32_t n =
            static_cast<std::uint32_t>(std::min<std::uint64_t>(len, remaining));
        if (n > 0) {
            int rc = inner_.program(block, offset, src, n);
            if (rc != LSFS_OK) return rc;
        }
        window_used_ += n;
        if (n < len) {
            fired_ = true;
            armed_ = false;
            throw PowerLoss();
        }
        return LSFS_OK;
    }

    return inner_.program(block, offset, src, len);
}

}  // namespace lsfs
