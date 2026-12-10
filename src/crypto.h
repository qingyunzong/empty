// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace tacacspp::detail {

// Apply the RFC 8907 section 3.7 MD5 pseudo-random pad XOR in place. XOR is
// symmetric, so the same routine both obfuscates (encryption) and
// deobfuscates (decryption) a TACACS+ body.
//
//   pseudo_pad_1 = MD5(session_id | version | seq_no | secret | previous)
//   pseudo_pad_n = MD5(session_id | version | seq_no | secret | pseudo_pad_(n-1))
//
// All octets of the body are covered. Empty bodies are no-ops.
void apply_pseudo_random_pad(
    std::span<std::uint8_t> body, std::uint32_t session_id,
    std::uint8_t version, std::uint8_t seq_no,
    std::string_view shared_secret) noexcept;

}  // namespace tacacspp::detail
