#include "vmig/sha256.hpp"

#include <cstring>

namespace vmig {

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

std::uint32_t rotr32(std::uint32_t value, unsigned amount) {
    return (value >> amount) | (value << (32U - amount));
}

void storeBe32(std::uint8_t* destination, std::uint32_t value) {
    destination[0] = static_cast<std::uint8_t>((value >> 24) & 0xFFU);
    destination[1] = static_cast<std::uint8_t>((value >> 16) & 0xFFU);
    destination[2] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
    destination[3] = static_cast<std::uint8_t>(value & 0xFFU);
}

} // namespace

Sha256::Sha256() {
    state_ = {
        0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U
    };
}

void Sha256::transform(const std::uint8_t block[64]) {
    std::array<std::uint32_t, 64> words{};
    for (unsigned i = 0; i < 16; ++i) {
        const std::size_t offset = static_cast<std::size_t>(i) * 4U;
        words[i] = (static_cast<std::uint32_t>(block[offset]) << 24) |
                   (static_cast<std::uint32_t>(block[offset + 1U]) << 16) |
                   (static_cast<std::uint32_t>(block[offset + 2U]) << 8) |
                   static_cast<std::uint32_t>(block[offset + 3U]);
    }
    for (unsigned i = 16; i < 64; ++i) {
        const std::uint32_t w15 = words[i - 15U];
        const std::uint32_t w2 = words[i - 2U];
        const std::uint32_t s0 = rotr32(w15, 7U) ^ rotr32(w15, 18U) ^ (w15 >> 3U);
        const std::uint32_t s1 = rotr32(w2, 17U) ^ rotr32(w2, 19U) ^ (w2 >> 10U);
        words[i] = words[i - 16U] + s0 + words[i - 7U] + s1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];

    for (unsigned i = 0; i < 64; ++i) {
        const std::uint32_t s1 = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t temp1 = h + s1 + ch + kRoundConstants[i] + words[i];
        const std::uint32_t s0 = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t temp2 = s0 + maj;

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

void Sha256::update(const std::uint8_t* data, std::size_t length) {
    if (finalized_ || data == nullptr) {
        return;
    }

    bit_length_ += static_cast<std::uint64_t>(length) * 8U;

    while (length > 0) {
        const std::size_t available = 64U - buffer_length_;
        const std::size_t chunk = length < available ? length : available;
        std::memcpy(buffer_.data() + buffer_length_, data, chunk);
        buffer_length_ += chunk;
        data += chunk;
        length -= chunk;

        if (buffer_length_ == 64U) {
            transform(buffer_.data());
            buffer_length_ = 0;
        }
    }
}

void Sha256::update(const std::vector<std::uint8_t>& data) {
    update(data.data(), data.size());
}

void Sha256::finalize(std::array<std::uint8_t, kSha256DigestSize>& digest) {
    if (finalized_) {
        digest.fill(0);
        return;
    }
    finalized_ = true;

    const std::size_t padding_offset = buffer_length_;
    buffer_[padding_offset] = 0x80U;
    buffer_length_ = padding_offset + 1U;

    if (buffer_length_ > 56U) {
        while (buffer_length_ < 64U) {
            buffer_[buffer_length_++] = 0U;
        }
        transform(buffer_.data());
        buffer_length_ = 0;
    }

    while (buffer_length_ < 56U) {
        buffer_[buffer_length_++] = 0U;
    }

    for (int shift = 56; shift >= 0; shift -= 8) {
        buffer_[buffer_length_++] =
            static_cast<std::uint8_t>((bit_length_ >> shift) & 0xFFU);
    }
    transform(buffer_.data());

    for (unsigned i = 0; i < 8; ++i) {
        storeBe32(digest.data() + static_cast<std::size_t>(i) * 4U, state_[i]);
    }
}

std::array<std::uint8_t, kSha256DigestSize> Sha256::hash(
    const std::uint8_t* data, std::size_t length) {
    Sha256 hasher;
    hasher.update(data, length);
    std::array<std::uint8_t, kSha256DigestSize> digest{};
    hasher.finalize(digest);
    return digest;
}

std::array<std::uint8_t, kSha256DigestSize> Sha256::hash(
    const std::vector<std::uint8_t>& data) {
    return hash(data.data(), data.size());
}

std::array<std::uint8_t, kSha256DigestSize> Sha256::hashString(const std::string& text) {
    return hash(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
}

} // namespace vmig
