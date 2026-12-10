// SPDX-License-Identifier: MIT
// Test-only helpers that build wire-format Ethernet/PPPoE byte vectors.

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace pppoe_test {

inline void put_be16(std::vector<uint8_t>& v, uint16_t value) {
    v.push_back(static_cast<uint8_t>(value >> 8));
    v.push_back(static_cast<uint8_t>(value & 0xFF));
}

struct TagSpec {
    uint16_t type;
    std::vector<uint8_t> value;

    static TagSpec eol() { return TagSpec{0x0000, {}}; }
    static TagSpec service_name(const std::vector<uint8_t>& v = {}) {
        return TagSpec{0x0101, v};
    }
    static TagSpec host_uniq(const std::vector<uint8_t>& v) {
        return TagSpec{0x0103, v};
    }
    static TagSpec ac_cookie(const std::vector<uint8_t>& v) {
        return TagSpec{0x0104, v};
    }
};

inline std::vector<uint8_t> build_tag(const TagSpec& tag) {
    std::vector<uint8_t> out;
    put_be16(out, tag.type);
    put_be16(out, static_cast<uint16_t>(tag.value.size()));
    out.insert(out.end(), tag.value.begin(), tag.value.end());
    return out;
}

// Builds a bare PPPoE frame (6-byte header + payload). When declare_length is
// nullopt the Length field is computed from the payload, allowing callers to
// inject an inconsistent length to test closure checks.
struct PppoeFrameBuilder {
    uint8_t ver_type = 0x11;
    uint8_t code = 0x09;                 // PADI
    uint16_t session_id = 0x0000;
    std::vector<uint8_t> payload;
    std::optional<uint16_t> declare_length;
    std::size_t padding_bytes = 0;

    PppoeFrameBuilder& set_code(uint8_t value) {
        code = value;
        return *this;
    }
    PppoeFrameBuilder& set_session_id(uint16_t value) {
        session_id = value;
        return *this;
    }
    PppoeFrameBuilder& set_ver_type(uint8_t value) {
        ver_type = value;
        return *this;
    }
    PppoeFrameBuilder& raw_payload(std::vector<uint8_t> bytes) {
        payload = std::move(bytes);
        return *this;
    }
    PppoeFrameBuilder& tags(std::vector<TagSpec> specs) {
        payload.clear();
        for (const auto& tag : specs) {
            auto wire = build_tag(tag);
            payload.insert(payload.end(), wire.begin(), wire.end());
        }
        return *this;
    }
    PppoeFrameBuilder& force_length(uint16_t value) {
        declare_length = value;
        return *this;
    }
    PppoeFrameBuilder& pad(std::size_t bytes) {
        padding_bytes = bytes;
        return *this;
    }

    std::vector<uint8_t> build() const {
        std::vector<uint8_t> out;
        out.reserve(6 + payload.size());
        out.push_back(ver_type);
        out.push_back(code);
        put_be16(out, session_id);
        const uint16_t length =
            declare_length.value_or(static_cast<uint16_t>(payload.size()));
        put_be16(out, length);
        out.insert(out.end(), payload.begin(), payload.end());
        out.resize(out.size() + padding_bytes, 0);
        return out;
    }
};

// Wraps a bare PPPoE frame in an Ethernet II frame, optionally with VLAN tags.
inline std::vector<uint8_t> wrap_ethernet(
    const std::vector<uint8_t>& pppoe,
    uint16_t ethertype = 0x8863,
    std::vector<uint16_t> vlan_ethertypes = {}) {
    std::vector<uint8_t> out;
    for (int i = 0; i < 6; ++i) out.push_back(0x02);  // DA
    for (int i = 0; i < 6; ++i) out.push_back(0x03);  // SA
    for (uint16_t vlan : vlan_ethertypes) {
        put_be16(out, vlan);
        put_be16(out, 0x0064);  // TCI (PCP/DEI/VID)
    }
    put_be16(out, ethertype);
    out.insert(out.end(), pppoe.begin(), pppoe.end());
    return out;
}

}  // namespace pppoe_test
