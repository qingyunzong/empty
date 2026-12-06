#ifndef DHT_HASH_HPP
#define DHT_HASH_HPP

#include <cstdint>
#include <string>
#include <string_view>

namespace dht {

// 32-bit Davies-Meyer hash of a file name.
//
// The compression primitive is a keyed 32-bit block cipher (a 16-round
// Feistel network). Each message block is used as the round key and the
// Davies-Meyer feed-forward XOR (H_i = E_{M_i}(H_{i-1}) XOR H_{i-1}) makes
// the construction a one-way hash rather than an invertible cipher. This is
// the same construction family used by GlusterFS's DHT name hash; the exact
// constants differ because the library is fully self contained.
std::uint32_t hash_name(std::string_view name) noexcept;

// Hexadecimal representation of a 32-bit hash value (8 lower-case digits).
std::string to_hex(std::uint32_t value);

}  // namespace dht

#endif  // DHT_HASH_HPP
