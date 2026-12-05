#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace dm_integrity {

// Minimal sector-addressable block device interface implemented by the virtual
// block driver backend (or by the in-memory test device).
class IBlockDevice {
public:
    virtual ~IBlockDevice() = default;

    virtual uint64_t sector_count() const = 0;
    virtual uint32_t sector_size() const = 0;

    // Reads/writes exactly sector_size() bytes at `sector`.
    virtual bool read_sector(uint64_t sector, uint8_t* buffer) const = 0;
    virtual bool write_sector(uint64_t sector, const uint8_t* buffer) = 0;

    // Barrier for volatile write caches. The memory backend is a no-op.
    virtual bool flush() { return true; }
};

// Byte-granular access over the sector interface. Transparently gathers tags
// that straddle metadata sector boundaries and performs read-modify-write for
// partial sector updates.
bool read_byte_range(IBlockDevice& device, uint64_t byte_offset, uint8_t* out, size_t length);
bool write_byte_range(IBlockDevice& device, uint64_t byte_offset, const uint8_t* in, size_t length);

// In-memory block device used by tests, examples and embedded unit bring-up.
class MemoryBlockDevice final : public IBlockDevice {
public:
    MemoryBlockDevice(uint64_t sector_count, uint32_t sector_size = 512);

    uint64_t sector_count() const override { return sector_count_; }
    uint32_t sector_size() const override { return sector_size_; }

    bool read_sector(uint64_t sector, uint8_t* buffer) const override;
    bool write_sector(uint64_t sector, const uint8_t* buffer) override;

    // Test/debug helpers operating on the raw byte image.
    std::vector<uint8_t>& storage() { return storage_; }
    const std::vector<uint8_t>& storage() const { return storage_; }

    bool read_byte_at(uint64_t byte_offset, uint8_t* value) const;
    bool write_byte_at(uint64_t byte_offset, uint8_t value);
    // Flips one bit (bit index 0..7) of the byte at byte_offset.
    bool flip_bit(uint64_t byte_offset, unsigned bit_index);

private:
    uint64_t sector_count_;
    uint32_t sector_size_;
    std::vector<uint8_t> storage_;
};

}  // namespace dm_integrity
