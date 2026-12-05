#pragma once

#include <cstddef>
#include <cstdint>

namespace lz4f {

// Canonical xxHash32 (xxHash 0.1.1, little-endian, seed 0 by default).
// Pure C++17, zero dependencies. Produces identical output to the reference
// implementation used by LZ4 Frame content/block/header checksums.
class XxHash32 {
public:
    explicit XxHash32(uint32_t seed = 0) noexcept { reset(seed); }

    void reset(uint32_t seed = 0) noexcept {
        v1_ = seed + kPrime1 + kPrime2;
        v2_ = seed + kPrime2;
        v3_ = seed;
        v4_ = seed - kPrime1;
        totalLen_ = 0;
        memSize_ = 0;
    }

    void update(const uint8_t* data, std::size_t len) noexcept {
        totalLen_ += static_cast<uint64_t>(len);

        if (len == 0) {
            return;
        }

        if (memSize_ != 0) {
            const uint32_t capacity = kBlockSize - memSize_;
            const uint32_t fill =
                len < capacity ? static_cast<uint32_t>(len) : capacity;
            for (uint32_t i = 0; i < fill; ++i) {
                mem_[memSize_ + i] = data[i];
            }
            memSize_ += fill;
            data += fill;
            len -= fill;
            if (memSize_ == kBlockSize) {
                processStripe(mem_);
                memSize_ = 0;
            } else {
                return;
            }
        }

        while (len >= kBlockSize) {
            processStripe(data);
            data += kBlockSize;
            len -= kBlockSize;
        }

        if (len != 0) {
            for (std::size_t i = 0; i < len; ++i) {
                mem_[i] = data[i];
            }
            memSize_ = static_cast<uint32_t>(len);
        }
    }

    uint32_t digest() const noexcept {
        uint32_t h;
        if (totalLen_ >= kBlockSize) {
            h = rotl(v1_, 1) + rotl(v2_, 7) + rotl(v3_, 12) + rotl(v4_, 18);
        } else {
            h = v3_ + kPrime5;
        }
        h += static_cast<uint32_t>(totalLen_);

        uint32_t pos = 0;
        while (pos + 4 <= memSize_) {
            h += readLe32(mem_, pos) * kPrime3;
            h = rotl(h, 17) * kPrime4;
            pos += 4;
        }
        while (pos < memSize_) {
            h += static_cast<uint32_t>(mem_[pos]) * kPrime5;
            h = rotl(h, 11) * kPrime1;
            ++pos;
        }

        h ^= h >> 15;
        h *= kPrime2;
        h ^= h >> 13;
        h *= kPrime3;
        h ^= h >> 16;
        return h;
    }

    static uint32_t hash(const uint8_t* data, std::size_t len, uint32_t seed = 0) noexcept {
        XxHash32 hasher(seed);
        hasher.update(data, len);
        return hasher.digest();
    }

private:
    static constexpr uint32_t kPrime1 = 2654435761U;
    static constexpr uint32_t kPrime2 = 2246822519U;
    static constexpr uint32_t kPrime3 = 3266489917U;
    static constexpr uint32_t kPrime4 = 668265263U;
    static constexpr uint32_t kPrime5 = 374761393U;
    static constexpr uint32_t kBlockSize = 16;

    static uint32_t rotl(uint32_t x, uint32_t r) noexcept {
        return (x << r) | (x >> (32U - r));
    }

    static uint32_t readLe32(const uint8_t* p, uint32_t off) noexcept {
        return static_cast<uint32_t>(p[off]) |
               (static_cast<uint32_t>(p[off + 1]) << 8) |
               (static_cast<uint32_t>(p[off + 2]) << 16) |
               (static_cast<uint32_t>(p[off + 3]) << 24);
    }

    static uint32_t round(uint32_t acc, uint32_t input) noexcept {
        acc += input * kPrime2;
        acc = rotl(acc, 13);
        return acc * kPrime1;
    }

    void processStripe(const uint8_t* p) noexcept {
        v1_ = round(v1_, readLe32(p, 0));
        v2_ = round(v2_, readLe32(p, 4));
        v3_ = round(v3_, readLe32(p, 8));
        v4_ = round(v4_, readLe32(p, 12));
    }

    uint32_t v1_;
    uint32_t v2_;
    uint32_t v3_;
    uint32_t v4_;
    uint64_t totalLen_;
    uint32_t memSize_;
    uint8_t mem_[kBlockSize]{};
};

}  // namespace lz4f
