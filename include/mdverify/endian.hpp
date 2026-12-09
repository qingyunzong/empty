#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "mdverify/types.hpp"

namespace mdv {

// Bounds-checked little-endian reader. Every access validates the full field
// width against the remaining bytes; no read ever escapes the input span, so a
// truncated / hostile metadata image cannot drive an out-of-bounds access.
class ByteReader {
public:
    explicit ByteReader(ByteView data) noexcept : data_(data) {}

    bool can_read(std::size_t offset, std::size_t length) const noexcept {
        // Guard against offset + length wrap-around on 32/64-bit size_t.
        return offset <= data_.size() && length <= data_.size() - offset;
    }

    std::size_t size() const noexcept { return data_.size(); }
    std::size_t remaining() const noexcept { return data_.size() - pos_; }
    std::size_t position() const noexcept { return pos_; }

    bool read_u8(std::size_t offset, std::uint8_t& out) const noexcept {
        if (!can_read(offset, 1)) return false;
        out = data_[offset];
        return true;
    }

    bool read_u16(std::size_t offset, std::uint16_t& out) const noexcept {
        if (!can_read(offset, 2)) return false;
        out = static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(data_[offset]) |
            static_cast<std::uint16_t>(
                static_cast<std::uint16_t>(data_[offset + 1]) << 8));
        return true;
    }

    bool read_u32(std::size_t offset, std::uint32_t& out) const noexcept {
        if (!can_read(offset, 4)) return false;
        out = static_cast<std::uint32_t>(data_[offset]) |
              (static_cast<std::uint32_t>(data_[offset + 1]) << 8) |
              (static_cast<std::uint32_t>(data_[offset + 2]) << 16) |
              (static_cast<std::uint32_t>(data_[offset + 3]) << 24);
        return true;
    }

    bool read_u64(std::size_t offset, std::uint64_t& out) const noexcept {
        std::uint32_t lo = 0;
        std::uint32_t hi = 0;
        if (!read_u32(offset, lo) || !read_u32(offset + 4, hi)) return false;
        out = static_cast<std::uint64_t>(lo) |
              (static_cast<std::uint64_t>(hi) << 32);
        return true;
    }

    bool read_bytes(std::size_t offset, std::size_t length,
                    std::span<const std::uint8_t>& out) const noexcept {
        if (!can_read(offset, length)) return false;
        out = data_.subspan(offset, length);
        return true;
    }

    // Sequential helpers used by bitmap walks.
    bool advance_u32(std::uint32_t& out) noexcept {
        if (!read_u32(pos_, out)) return false;
        pos_ += 4;
        return true;
    }

    bool advance_u64(std::uint64_t& out) noexcept {
        if (!read_u64(pos_, out)) return false;
        pos_ += 8;
        return true;
    }

    bool skip(std::size_t bytes) noexcept {
        if (!can_read(pos_, bytes)) return false;
        pos_ += bytes;
        return true;
    }

private:
    ByteView data_;
    std::size_t pos_{0};
};

} // namespace mdv
