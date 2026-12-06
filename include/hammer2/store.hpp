#pragma once

#include <cstdint>
#include <vector>

#include "hammer2/blockref.hpp"
#include "hammer2/device.hpp"

namespace hammer2 {

class BlockStore {
public:
    explicit BlockStore(IBlockDevice& device) : device_(device) {}

    std::vector<std::uint8_t> read_raw(std::uint64_t offset, std::size_t length) const {
        std::vector<std::uint8_t> buffer(length);
        device_.read(offset, buffer.data(), length);
        ++raw_read_count_;
        raw_bytes_read_ += length;
        return buffer;
    }

    void write_raw(std::uint64_t offset, const std::vector<std::uint8_t>& bytes) {
        device_.write(offset, bytes.data(), bytes.size());
        ++raw_write_count_;
        raw_bytes_written_ += bytes.size();
    }

    std::vector<std::uint8_t> read_block(const BlockRef& ref) const {
        const std::uint32_t size = block_size_from_radix(ref.radix);
        std::vector<std::uint8_t> block = read_raw(ref.offset, size);
        ++block_read_count_;
        return block;
    }

    void write_block_at(const BlockRef& ref, const std::vector<std::uint8_t>& block) {
        const std::uint32_t size = block_size_from_radix(ref.radix);
        if (block.size() != size) {
            throw Hammer2Error("block payload size does not match BlockRef radix");
        }
        write_raw(ref.offset, block);
        ++block_write_count_;
    }

    std::uint64_t block_reads() const noexcept { return block_read_count_; }
    std::uint64_t raw_reads() const noexcept { return raw_read_count_; }
    std::uint64_t block_writes() const noexcept { return block_write_count_; }
    std::uint64_t raw_writes() const noexcept { return raw_write_count_; }
    std::uint64_t bytes_read() const noexcept { return raw_bytes_read_; }
    std::uint64_t bytes_written() const noexcept { return raw_bytes_written_; }

    void reset_statistics() noexcept {
        block_read_count_ = 0;
        raw_read_count_ = 0;
        block_write_count_ = 0;
        raw_write_count_ = 0;
        raw_bytes_read_ = 0;
        raw_bytes_written_ = 0;
    }

private:
    IBlockDevice& device_;
    mutable std::uint64_t block_read_count_ = 0;
    mutable std::uint64_t raw_read_count_ = 0;
    std::uint64_t block_write_count_ = 0;
    std::uint64_t raw_write_count_ = 0;
    mutable std::uint64_t raw_bytes_read_ = 0;
    std::uint64_t raw_bytes_written_ = 0;
};

} // namespace hammer2
