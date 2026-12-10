// SPDX-License-Identifier: MIT

#include "crypto.h"

#include <array>

#include "md5.h"

namespace tacacspp::detail {

void apply_pseudo_random_pad(
    std::span<std::uint8_t> body, std::uint32_t session_id,
    std::uint8_t version, std::uint8_t seq_no,
    std::string_view shared_secret) noexcept {
  if (body.empty()) {
    return;
  }

  std::array<std::uint8_t, 16> prefix{};
  prefix[0] = static_cast<std::uint8_t>(session_id >> 24);
  prefix[1] = static_cast<std::uint8_t>(session_id >> 16);
  prefix[2] = static_cast<std::uint8_t>(session_id >> 8);
  prefix[3] = static_cast<std::uint8_t>(session_id);
  prefix[4] = version;
  prefix[5] = seq_no;

  std::array<std::uint8_t, 16> previous{};
  bool have_previous = false;
  std::size_t offset = 0;
  while (offset < body.size()) {
    // Each block is an independent MD5 over the fixed prefix, the secret and,
    // for n > 1, the immediately preceding digest.
    Md5 md5;
    md5.update(std::span<const std::uint8_t>(prefix.data(), 6));
    md5.update(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(shared_secret.data()),
        shared_secret.size()));
    if (have_previous) {
      md5.update(previous);
    }
    previous = md5.finish();
    have_previous = true;

    const std::size_t take =
        (body.size() - offset) < previous.size()
            ? (body.size() - offset)
            : previous.size();
    for (std::size_t i = 0; i < take; ++i) {
      body[offset + i] ^= previous[i];
    }
    offset += take;
  }
}

}  // namespace tacacspp::detail
