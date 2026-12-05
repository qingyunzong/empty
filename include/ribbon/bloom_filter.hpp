#pragma once

#include "ribbon/ribbon.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace ribbon {

class BloomFilter {
public:
    BloomFilter(size_t expected_keys,
                uint8_t fingerprint_bits,
                uint64_t seed = 0x424c4f4f4d3137ULL)
        : seed_(seed) {
        if (expected_keys == 0) {
            bit_count_ = kRibbonWidth;
            hash_count_ = 1;
            bits_.assign((bit_count_ + 63U) / 64U, 0ULL);
            return;
        }

        constexpr double kLn2 = 0.693147180559945309417232121458;
        const double target_bits = static_cast<double>(fingerprint_bits);
        const double required_bits =
            std::ceil(static_cast<double>(expected_keys) * target_bits / kLn2);
        bit_count_ = static_cast<uint64_t>(required_bits);
        if (bit_count_ < kRibbonWidth) {
            bit_count_ = kRibbonWidth;
        }

        const double optimal_hashes =
            (static_cast<double>(bit_count_) / static_cast<double>(expected_keys)) *
            kLn2;
        hash_count_ = static_cast<uint32_t>(std::max(
            1.0, std::round(optimal_hashes)));
        bits_.assign(static_cast<size_t>((bit_count_ + 63U) / 64U), 0ULL);
    }

    void add(std::string_view key) {
        const HashPair hashes = makeHashes(key);
        for (uint32_t index = 0; index < hash_count_; ++index) {
            const uint64_t mixed =
                hashes.first + static_cast<uint64_t>(index) * hashes.second +
                static_cast<uint64_t>(index) * 0x9e3779b97f4a7c15ULL;
            const uint64_t bit_index = mixed % bit_count_;
            bits_[static_cast<size_t>(bit_index >> 6)] |=
                1ULL << static_cast<unsigned>(bit_index & 63ULL);
        }
    }

    bool contains(std::string_view key) const {
        const HashPair hashes = makeHashes(key);
        for (uint32_t index = 0; index < hash_count_; ++index) {
            const uint64_t mixed =
                hashes.first + static_cast<uint64_t>(index) * hashes.second +
                static_cast<uint64_t>(index) * 0x9e3779b97f4a7c15ULL;
            const uint64_t bit_index = mixed % bit_count_;
            const uint64_t word = bits_[static_cast<size_t>(bit_index >> 6)];
            if ((word & (1ULL << static_cast<unsigned>(bit_index & 63ULL))) == 0) {
                return false;
            }
        }
        return true;
    }

    uint64_t bitCount() const noexcept {
        return bit_count_;
    }

    size_t byteCount() const noexcept {
        return static_cast<size_t>((bit_count_ + 7U) / 8U);
    }

    uint32_t hashCount() const noexcept {
        return hash_count_;
    }

private:
    struct HashPair {
        uint64_t first;
        uint64_t second;
    };

    HashPair makeHashes(std::string_view key) const {
        return HashPair{hashBytes(key, seed_),
                        hashBytes(key, seed_ ^ 0xd1b54a32d192ed03ULL)};
    }

    uint64_t bit_count_;
    uint32_t hash_count_;
    uint64_t seed_;
    std::vector<uint64_t> bits_;
};

}  // namespace ribbon
