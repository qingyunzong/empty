#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace autopath {

// Minimal, dependency-free IP address representation.  The forwarder receives
// the source address as text from its socket layer, so normalising IPv4 and
// IPv6 here keeps the per-Pod lookup deterministic and case-insensitive.
struct IpAddress {
    bool is_v6 = false;
    std::array<std::uint8_t, 16> bytes{};

    static std::optional<IpAddress> parse(std::string_view text) noexcept;

    std::string to_string() const;

    bool operator==(const IpAddress& other) const noexcept;
    bool operator!=(const IpAddress& other) const noexcept { return !(*this == other); }
};

} // namespace autopath
