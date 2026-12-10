// SPDX-License-Identifier: MIT
// Minimal embedding example: validate one Ethernet-captured PPPoE frame.

#include <cstdio>
#include <span>

#include "pppoe/pppoe.hpp"

int main() {
    // Ethernet II (untagged) carrying a PADI with a Host-Uniq tag.
    static constexpr uint8_t frame[] = {
        // DA / SA
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01,
        0x02, 0x00, 0x00, 0x00, 0x00, 0x02,
        // EtherType 0x8863 (PPPoE Discovery)
        0x88, 0x63,
        // PPPoE header: VER/TYPE 0x11, PADI, SID 0, Length 16
        0x11, 0x09, 0x00, 0x00, 0x00, 0x10,
        // Service-Name (empty), Host-Uniq (4), End-Of-List
        0x01, 0x01, 0x00, 0x00,
        0x01, 0x03, 0x00, 0x04, 0xCA, 0xFE, 0xBA, 0xBE,
        0x00, 0x00, 0x00, 0x00};

    pppoe::EthernetParseOptions options;
    pppoe::ParseResult result =
        pppoe::parse_ethernet(std::span(frame), options);

    if (!result) {
        std::printf("rejected: %s\n", pppoe::to_string(result.status));
        return 1;
    }

    const auto& packet = result.packet;
    std::printf("accepted code=0x%02X sid=%u tags=%u payload=%u\n",
                static_cast<unsigned>(packet.code), packet.session_id,
                packet.tag_count, packet.payload_length);
    if (packet.has_host_uniq()) {
        std::printf("Host-Uniq (%zu bytes):", packet.host_uniq.size());
        for (uint8_t byte : packet.host_uniq) {
            std::printf(" %02X", byte);
        }
        std::printf("\n");
    }
    return 0;
}
