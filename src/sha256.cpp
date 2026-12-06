#include "hammer2/sha256.hpp"

#include <algorithm>
#include <cstring>

namespace hammer2 {

namespace {

constexpr std::array<std::uint32_t, 64> kRoundConstants = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
    0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
    0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
    0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
    0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
    0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

constexpr std::uint32_t rotate_right(std::uint32_t value, unsigned int bits) {
    return (value >> bits) | (value << (32U - bits));
}

void store_be32(std::uint8_t* output, std::uint32_t value) {
    output[0] = static_cast<std::uint8_t>((value >> 24) & 0xffU);
    output[1] = static_cast<std::uint8_t>((value >> 16) & 0xffU);
    output[2] = static_cast<std::uint8_t>((value >> 8) & 0xffU);
    output[3] = static_cast<std::uint8_t>(value & 0xffU);
}

void store_be64(std::uint8_t* output, std::uint64_t value) {
    for (std::size_t index = 0; index < 8; ++index) {
        const unsigned int shift = static_cast<unsigned int>((7 - index) * 8);
        output[index] = static_cast<std::uint8_t>((value >> shift) & 0xffULL);
    }
}

} // namespace

Sha256::Sha256() {
    state_ = {
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U
    };
}

void Sha256::update(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr && size != 0) {
        return;
    }

    total_length_ += size;
    std::size_t offset = 0;
    if (buffer_length_ != 0) {
        const std::size_t needed = 64U - buffer_length_;
        const std::size_t copied = std::min(needed, size);
        std::memcpy(buffer_.data() + buffer_length_, data + offset, copied);
        buffer_length_ += copied;
        offset += copied;
        if (buffer_length_ == 64U) {
            compress(buffer_.data());
            buffer_length_ = 0;
        }
    }

    while (offset + 64U <= size) {
        compress(data + offset);
        offset += 64U;
    }

    if (offset < size) {
        const std::size_t remaining = size - offset;
        std::memcpy(buffer_.data(), data + offset, remaining);
        buffer_length_ = remaining;
    }
}

void Sha256::update(const std::vector<std::uint8_t>& data) {
    update(data.data(), data.size());
}

Sha256Digest Sha256::finish() {
    const std::uint64_t bit_length = total_length_ * 8ULL;
    buffer_[buffer_length_++] = 0x80U;

    if (buffer_length_ > 56U) {
        while (buffer_length_ < 64U) {
            buffer_[buffer_length_++] = 0U;
        }
        compress(buffer_.data());
        buffer_length_ = 0;
    }

    while (buffer_length_ < 56U) {
        buffer_[buffer_length_++] = 0U;
    }
    store_be64(buffer_.data() + 56, bit_length);
    compress(buffer_.data());

    Sha256Digest digest{};
    for (std::size_t index = 0; index < 8; ++index) {
        store_be32(digest.data() + index * 4U, state_[index]);
    }
    return digest;
}

Sha256Digest Sha256::hash(const std::uint8_t* data, std::size_t size) {
    Sha256 hasher;
    hasher.update(data, size);
    return hasher.finish();
}

Sha256Digest Sha256::hash(const std::vector<std::uint8_t>& data) {
    return hash(data.data(), data.size());
}

void Sha256::compress(const std::uint8_t* block) {
    std::array<std::uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16; ++index) {
        const std::size_t byte = index * 4U;
        words[index] = (static_cast<std::uint32_t>(block[byte]) << 24) |
                       (static_cast<std::uint32_t>(block[byte + 1]) << 16) |
                       (static_cast<std::uint32_t>(block[byte + 2]) << 8) |
                       static_cast<std::uint32_t>(block[byte + 3]);
    }

    for (std::size_t index = 16; index < 64; ++index) {
        const std::uint32_t word = words[index - 15];
        const std::uint32_t sigma0 =
            rotate_right(word, 7U) ^ rotate_right(word, 18U) ^ (word >> 3);
        const std::uint32_t word2 = words[index - 2];
        const std::uint32_t sigma1 =
            rotate_right(word2, 17U) ^ rotate_right(word2, 19U) ^ (word2 >> 10);
        words[index] = words[index - 16] + sigma0 + words[index - 7] + sigma1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];

    for (std::size_t index = 0; index < 64; ++index) {
        const std::uint32_t sigma1 =
            rotate_right(e, 6U) ^ rotate_right(e, 11U) ^ rotate_right(e, 25U);
        const std::uint32_t choice = (e & f) ^ ((~e) & g);
        const std::uint32_t temp1 = h + sigma1 + choice + kRoundConstants[index] + words[index];
        const std::uint32_t sigma0 =
            rotate_right(a, 2U) ^ rotate_right(a, 13U) ^ rotate_right(a, 22U);
        const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t temp2 = sigma0 + majority;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

Sha256Digest sha256(const std::uint8_t* data, std::size_t size) {
    return Sha256::hash(data, size);
}

Sha256Digest sha256(const std::vector<std::uint8_t>& data) {
    return Sha256::hash(data);
}

std::string to_hex(const Sha256Digest& digest) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string result;
    result.resize(digest.size() * 2U);
    for (std::size_t index = 0; index < digest.size(); ++index) {
        result[index * 2U] = kDigits[(digest[index] >> 4) & 0x0fU];
        result[index * 2U + 1U] = kDigits[digest[index] & 0x0fU];
    }
    return result;
}

bool constant_time_equal(const Sha256Digest& left, const Sha256Digest& right) {
    std::uint8_t difference = 0;
    for (std::size_t index = 0; index < left.size(); ++index) {
        difference = static_cast<std::uint8_t>(difference | (left[index] ^ right[index]));
    }
    return difference == 0;
}

} // namespace hammer2
