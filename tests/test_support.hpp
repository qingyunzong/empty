#ifndef SPARSE_VERIFY_TEST_SUPPORT_HPP
#define SPARSE_VERIFY_TEST_SUPPORT_HPP

#include "sparse_verify/sparse_verify.hpp"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <random>
#include <span>
#include <string>
#include <vector>

namespace sparse_verify::test {

inline void put_le16(std::vector<std::byte>& buf, std::size_t offset,
                     std::uint16_t value) {
    buf[offset] = static_cast<std::byte>(value & 0xFFu);
    buf[offset + 1] = static_cast<std::byte>((value >> 8) & 0xFFu);
}

inline void put_le32(std::vector<std::byte>& buf, std::size_t offset,
                     std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        buf[offset + static_cast<std::size_t>(i)] =
            static_cast<std::byte>((value >> (8 * i)) & 0xFFu);
    }
}

inline std::span<const std::byte> as_bytes(const std::vector<std::byte>& v) {
    return std::span<const std::byte>(v.data(), v.size());
}

// Builds well-formed and deliberately malformed sparse images in memory.
class ImageBuilder {
public:
    explicit ImageBuilder(std::uint32_t block_sz = 4096u)
        : block_sz_(block_sz) {}

    ImageBuilder& raw(const std::vector<std::byte>& payload) {
        const std::uint32_t blocks =
            static_cast<std::uint32_t>(payload.size() / block_sz_);
        append_chunk(static_cast<std::uint16_t>(ChunkType::kRaw),
                     static_cast<std::uint32_t>(payload.size()), blocks);
        data_.insert(data_.end(), payload.begin(), payload.end());
        total_blocks_ += blocks;
        return *this;
    }

    ImageBuilder& raw_blocks(std::uint32_t blocks, std::uint32_t seed = 1) {
        std::vector<std::byte> payload(
            static_cast<std::size_t>(blocks) * block_sz_);
        std::mt19937 rng(seed);
        for (std::byte& b : payload) {
            b = static_cast<std::byte>(rng() & 0xFFu);
        }
        return raw(payload);
    }

    ImageBuilder& fill(std::uint32_t blocks, std::uint32_t value) {
        append_chunk(static_cast<std::uint16_t>(ChunkType::kFill), 4u, blocks);
        const std::size_t at = data_.size();
        data_.resize(at + 4u);
        put_le32(data_, at, value);
        total_blocks_ += blocks;
        return *this;
    }

    ImageBuilder& dont_care(std::uint32_t blocks) {
        append_chunk(static_cast<std::uint16_t>(ChunkType::kDontCare), 0u,
                     blocks);
        total_blocks_ += blocks;
        return *this;
    }

    ImageBuilder& crc(std::uint32_t digest) {
        append_chunk(static_cast<std::uint16_t>(ChunkType::kCrc32), 4u, 0u);
        const std::size_t at = data_.size();
        data_.resize(at + 4u);
        put_le32(data_, at, digest);
        return *this;
    }

    // Emit a chunk with attacker-controlled raw fields, no payload handling.
    ImageBuilder& raw_chunk(std::uint16_t type, std::uint32_t chunk_sz,
                            std::uint32_t total_sz) {
        append_chunk(type, chunk_sz, total_sz);
        data_.resize(data_.size() + chunk_sz);
        return *this;
    }

    ImageBuilder& bytes(std::vector<std::byte> extra) {
        data_.insert(data_.end(), extra.begin(), extra.end());
        return *this;
    }

    ImageBuilder& truncate(std::size_t size) {
        data_.resize(size);
        return *this;
    }

    ImageBuilder& patch_u16(std::size_t offset, std::uint16_t value) {
        put_le16(data_, offset, value);
        return *this;
    }

    ImageBuilder& patch_u32(std::size_t offset, std::uint32_t value) {
        put_le32(data_, offset, value);
        return *this;
    }

    ImageBuilder& set_header_sizes(std::uint16_t file_hdr,
                                   std::uint16_t chunk_hdr) {
        file_hdr_override_ = file_hdr;
        chunk_hdr_override_ = chunk_hdr;
        return *this;
    }

    std::vector<std::byte> build() {
        std::vector<std::byte> out(kFileHeaderSize);
        put_le32(out, 0, kSparseMagic);
        put_le16(out, 4, kMajorVersion);
        put_le16(out, 6, kMinorVersion);
        put_le16(out, 8, file_hdr_override_);
        put_le16(out, 10, chunk_hdr_override_);
        put_le32(out, 12, block_sz_);
        put_le32(out, 16, total_blocks_);
        put_le32(out, 20, chunk_count_);
        put_le32(out, 24, 0u);
        out.insert(out.end(), data_.begin(), data_.end());
        return out;
    }

    static std::uint32_t expected_crc(const std::vector<std::byte>& image) {
        // Recompute over reconstructed output using library primitives: parse
        // structure manually enough to drive crc32().
        const std::uint32_t block_sz = load(image, 12);
        const std::uint32_t total_chunks = load(image, 20);
        std::uint32_t crc = 0;
        std::size_t cursor = kFileHeaderSize;
        for (std::uint32_t i = 0; i < total_chunks; ++i) {
            const std::uint16_t type = load16(image, cursor);
            const std::uint32_t chunk_sz = load(image, cursor + 4);
            const std::uint32_t total_sz = load(image, cursor + 8);
            const std::size_t payload = cursor + kChunkHeaderSize;
            if (type == static_cast<std::uint16_t>(ChunkType::kRaw)) {
                crc = sparse_verify::crc32(
                    crc, std::span<const std::byte>(image.data() + payload,
                                                     chunk_sz));
            } else if (type ==
                       static_cast<std::uint16_t>(ChunkType::kFill)) {
                const std::uint32_t value = load(image, payload);
                std::array<std::byte, 4> word{};
                for (int k = 0; k < 4; ++k) {
                    word[static_cast<std::size_t>(k)] =
                        static_cast<std::byte>((value >> (8 * k)) & 0xFFu);
                }
                std::uint64_t remaining =
                    static_cast<std::uint64_t>(total_sz) * block_sz;
                while (remaining > 0u) {
                    const std::size_t take = static_cast<std::size_t>(
                        std::min<std::uint64_t>(remaining, 4096u));
                    std::vector<std::byte> expanded(take);
                    for (std::size_t k = 0; k < take; ++k) {
                        expanded[k] = word[k % 4u];
                    }
                    crc = sparse_verify::crc32(crc, as_bytes(expanded));
                    remaining -= take;
                }
            }
            cursor = payload + chunk_sz;
        }
        return crc;
    }

private:
    static std::uint32_t load(const std::vector<std::byte>& b,
                              std::size_t off) {
        return static_cast<std::uint32_t>(
            static_cast<std::uint8_t>(b[off])) |
               (static_cast<std::uint32_t>(
                    static_cast<std::uint8_t>(b[off + 1]))
                << 8) |
               (static_cast<std::uint32_t>(
                    static_cast<std::uint8_t>(b[off + 2]))
                << 16) |
               (static_cast<std::uint32_t>(
                    static_cast<std::uint8_t>(b[off + 3]))
                << 24);
    }
    static std::uint16_t load16(const std::vector<std::byte>& b,
                                std::size_t off) {
        return static_cast<std::uint16_t>(
            static_cast<std::uint8_t>(b[off]) |
            (static_cast<std::uint16_t>(
                 static_cast<std::uint8_t>(b[off + 1]))
             << 8));
    }

    void append_chunk(std::uint16_t type, std::uint32_t chunk_sz,
                      std::uint32_t total_sz) {
        const std::size_t at = data_.size();
        data_.resize(at + kChunkHeaderSize);
        put_le16(data_, at, type);
        put_le16(data_, at + 2, 0u);
        put_le32(data_, at + 4, chunk_sz);
        put_le32(data_, at + 8, total_sz);
        ++chunk_count_;
    }

    std::uint32_t block_sz_;
    std::uint16_t file_hdr_override_ =
        static_cast<std::uint16_t>(kFileHeaderSize);
    std::uint16_t chunk_hdr_override_ =
        static_cast<std::uint16_t>(kChunkHeaderSize);
    std::uint32_t total_blocks_ = 0;
    std::uint32_t chunk_count_ = 0;
    std::vector<std::byte> data_;
};

}  // namespace sparse_verify::test

#endif  // SPARSE_VERIFY_TEST_SUPPORT_HPP
