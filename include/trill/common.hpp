#pragma once

#include <array>
#include <cstdint>

namespace trill {

using Nickname = std::uint16_t;
using VlanId = std::uint16_t;
using PortId = std::uint32_t;
using SystemId = std::array<std::uint8_t, 6>;

constexpr VlanId kMinVlanId = 1;
constexpr VlanId kMaxVlanId = 4094;

// TRILL nicknames 0x0000 and 0xFFC0..0xFFFF are reserved by RFC 6325.
constexpr Nickname kReservedNicknameLowStart = 0xFFC0;
constexpr Nickname kReservedNicknameLowEnd = 0xFFFF;

inline bool isReservedNickname(Nickname nickname) noexcept {
    return nickname == 0x0000 ||
           (nickname >= kReservedNicknameLowStart &&
            nickname <= kReservedNicknameLowEnd);
}

inline bool isValidVlan(VlanId vlan) noexcept {
    return vlan >= kMinVlanId && vlan <= kMaxVlanId;
}

// Lexicographic comparison of 6-byte system IDs; the larger one wins a tie.
inline int compareSystemId(const SystemId& lhs, const SystemId& rhs) noexcept {
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        if (lhs[i] != rhs[i]) {
            return lhs[i] < rhs[i] ? -1 : 1;
        }
    }
    return 0;
}

}  // namespace trill
