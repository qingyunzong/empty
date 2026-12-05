#include "dm_integrity/block_device.hpp"

#include <cstring>

namespace dm_integrity {

bool read_byte_range(IBlockDevice& device, uint64_t byte_offset, uint8_t* out, size_t length) {
    if (length == 0) {
        return true;
    }
    const uint32_t sector_size = device.sector_size();
    if (sector_size == 0) {
        return false;
    }
    const uint64_t first_sector = byte_offset / sector_size;
    const uint64_t last_sector = (byte_offset + static_cast<uint64_t>(length) - 1u) / sector_size;

    std::vector<uint8_t> sector(static_cast<size_t>(sector_size));
    size_t done = 0;
    for (uint64_t sector_index = first_sector; sector_index <= last_sector; ++sector_index) {
        if (!device.read_sector(sector_index, sector.data())) {
            return false;
        }
        const uint64_t sector_start = sector_index * sector_size;
        const uint64_t range_start = (sector_index == first_sector) ? byte_offset : sector_start;
        const uint64_t range_end = (sector_index == last_sector)
                                       ? byte_offset + static_cast<uint64_t>(length)
                                       : sector_start + sector_size;
        const size_t copy_length = static_cast<size_t>(range_end - range_start);
        const size_t in_sector_offset = static_cast<size_t>(range_start - sector_start);
        std::memcpy(out + done, sector.data() + in_sector_offset, copy_length);
        done += copy_length;
    }
    return done == length;
}

bool write_byte_range(IBlockDevice& device, uint64_t byte_offset, const uint8_t* in, size_t length) {
    if (length == 0) {
        return true;
    }
    const uint32_t sector_size = device.sector_size();
    if (sector_size == 0) {
        return false;
    }
    const uint64_t first_sector = byte_offset / sector_size;
    const uint64_t last_sector = (byte_offset + static_cast<uint64_t>(length) - 1u) / sector_size;

    std::vector<uint8_t> sector(static_cast<size_t>(sector_size));
    size_t done = 0;
    for (uint64_t sector_index = first_sector; sector_index <= last_sector; ++sector_index) {
        const uint64_t sector_start = sector_index * sector_size;
        const uint64_t range_start = (sector_index == first_sector) ? byte_offset : sector_start;
        const uint64_t range_end = (sector_index == last_sector)
                                       ? byte_offset + static_cast<uint64_t>(length)
                                       : sector_start + sector_size;
        const size_t copy_length = static_cast<size_t>(range_end - range_start);
        const size_t in_sector_offset = static_cast<size_t>(range_start - sector_start);

        // Read-modify-write so partial sector updates (tag packing) preserve
        // neighbouring tags in the same metadata sector.
        if (!device.read_sector(sector_index, sector.data())) {
            return false;
        }
        std::memcpy(sector.data() + in_sector_offset, in + done, copy_length);
        if (!device.write_sector(sector_index, sector.data())) {
            return false;
        }
        done += copy_length;
    }
    return done == length;
}

MemoryBlockDevice::MemoryBlockDevice(uint64_t sector_count, uint32_t sector_size)
    : sector_count_(sector_count), sector_size_(sector_size) {
    storage_.assign(static_cast<size_t>(sector_count) * static_cast<size_t>(sector_size), 0);
}

bool MemoryBlockDevice::read_sector(uint64_t sector, uint8_t* buffer) const {
    if (sector >= sector_count_) {
        return false;
    }
    const size_t offset = static_cast<size_t>(sector) * static_cast<size_t>(sector_size_);
    if (offset + sector_size_ > storage_.size()) {
        return false;
    }
    std::memcpy(buffer, storage_.data() + offset, sector_size_);
    return true;
}

bool MemoryBlockDevice::write_sector(uint64_t sector, const uint8_t* buffer) {
    if (sector >= sector_count_) {
        return false;
    }
    const size_t offset = static_cast<size_t>(sector) * static_cast<size_t>(sector_size_);
    if (offset + sector_size_ > storage_.size()) {
        return false;
    }
    std::memcpy(storage_.data() + offset, buffer, sector_size_);
    return true;
}

bool MemoryBlockDevice::read_byte_at(uint64_t byte_offset, uint8_t* value) const {
    if (byte_offset >= storage_.size()) {
        return false;
    }
    *value = storage_[static_cast<size_t>(byte_offset)];
    return true;
}

bool MemoryBlockDevice::write_byte_at(uint64_t byte_offset, uint8_t value) {
    if (byte_offset >= storage_.size()) {
        return false;
    }
    storage_[static_cast<size_t>(byte_offset)] = value;
    return true;
}

bool MemoryBlockDevice::flip_bit(uint64_t byte_offset, unsigned bit_index) {
    if (bit_index > 7u || byte_offset >= storage_.size()) {
        return false;
    }
    storage_[static_cast<size_t>(byte_offset)] ^= static_cast<uint8_t>(1u << bit_index);
    return true;
}

}  // namespace dm_integrity
