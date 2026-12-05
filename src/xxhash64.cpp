#include "zstd_lite/xxhash64.hpp"

#include <cstring>

namespace zstd_lite {
namespace {

constexpr std::uint64_t kPrime64c1 = 0x9E3779B185EBCA87ULL;
constexpr std::uint64_t kPrime64c2 = 0xC2B2AE3D27D4EB4FULL;
constexpr std::uint64_t kPrime64c3 = 0x165667B19E3779F9ULL;
constexpr std::uint64_t kPrime64c4 = 0x85EBCA77C2B2AE63ULL;
constexpr std::uint64_t kPrime64c5 = 0x27D4EB2F165667C5ULL;

std::uint64_t rotl64(std::uint64_t value, unsigned count) {
    return (value << count) | (value >> (64U - count));
}

std::uint64_t read_le64(const std::uint8_t* data) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(data[i]) << (8U * i);
    }
    return value;
}

std::uint32_t read_le32(const std::uint8_t* data) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(data[i]) << (8U * i);
    }
    return value;
}

std::uint64_t round64(std::uint64_t acc, std::uint64_t input) {
    acc += input * kPrime64c2;
    acc = rotl64(acc, 31);
    acc *= kPrime64c1;
    return acc;
}

std::uint64_t merge_round64(std::uint64_t acc, std::uint64_t input) {
    const std::uint64_t rounded = round64(0, input);
    acc ^= rounded;
    acc = acc * kPrime64c1 + kPrime64c4;
    return acc;
}

}  // namespace

XxHash64::XxHash64() {
    reset();
}

void XxHash64::reset() {
    length_ = 0;
    v_[0] = kPrime64c1 + kPrime64c2;
    v_[1] = kPrime64c2;
    v_[2] = 0;
    v_[3] = static_cast<std::uint64_t>(0) - kPrime64c1;
    std::memset(buffer_, 0, sizeof(buffer_));
    buffered_ = 0;
}

void XxHash64::consume_block(const std::uint8_t* block) {
    v_[0] = round64(v_[0], read_le64(block));
    v_[1] = round64(v_[1], read_le64(block + 8));
    v_[2] = round64(v_[2], read_le64(block + 16));
    v_[3] = round64(v_[3], read_le64(block + 24));
}

void XxHash64::update(const void* data, std::size_t size) {
    const std::uint8_t* input = static_cast<const std::uint8_t*>(data);
    length_ += size;

    if (buffered_ != 0) {
        const std::size_t needed = 32 - buffered_;
        if (size < needed) {
            std::memcpy(buffer_ + buffered_, input, size);
            buffered_ += size;
            return;
        }
        std::memcpy(buffer_ + buffered_, input, needed);
        consume_block(buffer_);
        input += needed;
        size -= needed;
        buffered_ = 0;
    }

    while (size >= 32) {
        consume_block(input);
        input += 32;
        size -= 32;
    }

    if (size != 0) {
        std::memcpy(buffer_, input, size);
        buffered_ = size;
    }
}

std::uint64_t XxHash64::digest() const {
    std::uint64_t hash = 0;
    if (length_ < 32) {
        hash = v_[2] + kPrime64c5;
    } else {
        hash = rotl64(v_[0], 1) + rotl64(v_[1], 7) + rotl64(v_[2], 12) +
               rotl64(v_[3], 18);
        hash = merge_round64(hash, v_[0]);
        hash = merge_round64(hash, v_[1]);
        hash = merge_round64(hash, v_[2]);
        hash = merge_round64(hash, v_[3]);
    }

    hash += length_;

    std::size_t remaining = static_cast<std::size_t>(length_ & 31U);
    const std::uint8_t* cursor = buffer_;
    while (remaining >= 8) {
        const std::uint64_t k1 = round64(0, read_le64(cursor));
        cursor += 8;
        hash ^= k1;
        hash = rotl64(hash, 27) * kPrime64c1 + kPrime64c4;
        remaining -= 8;
    }
    if (remaining >= 4) {
        hash ^= static_cast<std::uint64_t>(read_le32(cursor)) * kPrime64c1;
        cursor += 4;
        hash = rotl64(hash, 23) * kPrime64c2 + kPrime64c3;
        remaining -= 4;
    }
    while (remaining != 0) {
        hash ^= static_cast<std::uint64_t>(cursor[0]) * kPrime64c5;
        cursor += 1;
        hash = rotl64(hash, 11) * kPrime64c1;
        remaining -= 1;
    }

    hash ^= hash >> 33;
    hash *= kPrime64c2;
    hash ^= hash >> 29;
    hash *= kPrime64c3;
    hash ^= hash >> 32;
    return hash;
}

std::uint64_t xxhash64(const void* data, std::size_t size) {
    XxHash64 hasher;
    hasher.update(data, size);
    return hasher.digest();
}

}  // namespace zstd_lite
