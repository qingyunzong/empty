// SPDX-License-Identifier: MIT
// Deterministic differential-style fuzz: random byte streams and random
// mutations of valid frames must never trigger undefined behavior. Run this
// binary under AddressSanitizer + UBSan for the real guarantee.

#include "pppoe/pppoe.hpp"

#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

#include "frame_builder.hpp"

using namespace pppoe;
using namespace pppoe_test;

namespace {

const std::vector<TagSpec> kTags{
    TagSpec::service_name({0x61}),
    TagSpec::host_uniq({0x11, 0x22, 0x33, 0x44}),
    TagSpec::ac_cookie({0x55, 0x66, 0x77, 0x88}),
    TagSpec::eol()};

void exercise(std::span<const uint8_t> bytes) {
    ParsePolicy policies[]{ParsePolicy::rfc_default(),
                          ParsePolicy::permissive(),
                          ParsePolicy::strict()};
    for (const auto& policy : policies) {
        ParseResult result = parse_pppoe(bytes, policy);
        if (result.ok()) {
            // Every returned span must be fully inside the input buffer.
            const auto in_bounds = [&](std::span<const uint8_t> view) {
                return view.empty() ||
                       (view.data() >= bytes.data() &&
                        view.data() + view.size() <=
                            bytes.data() + bytes.size());
            };
            const bool p1 = in_bounds(result.packet.payload);
            const bool p2 = in_bounds(result.packet.session_data);
            const bool p3 = in_bounds(result.packet.host_uniq);
            const bool p4 = in_bounds(result.packet.ac_cookie);
            if (!p1 || !p2 || !p3 || !p4) {
                std::fprintf(stderr,
                             "OOB [%d%d%d%d] n=%zu status=%d\n",
                             p1, p2, p3, p4, bytes.size(),
                             static_cast<int>(result.status));
                std::abort();
            }
        }
    }
    EthernetParseOptions options;
    options.vlan_mode = VlanMode::QinQ;
    (void)parse_ethernet(bytes, options);
}

}  // namespace

int main() {
    std::mt19937 rng(0x2516'2516u);

    PppoeFrameBuilder base;
    base.set_code(0x09).tags(kTags);
    const std::vector<uint8_t> valid = base.build();

    // 1) Random mutations of a valid frame, at every length 0..full.
    for (int round = 0; round < 200'000; ++round) {
        std::vector<uint8_t> frame = valid;
        const int mutations = 1 + rng() % 6;
        for (int m = 0; m < mutations; ++m) {
            const std::size_t pos = rng() % frame.size();
            frame[pos] = static_cast<uint8_t>(rng());
        }
        const std::size_t len = rng() % (frame.size() + 1);
        frame.resize(len);
        exercise(frame);
    }

    // 2) Pure random byte streams with RFC-like first bytes.
    for (int round = 0; round < 200'000; ++round) {
        const std::size_t len = rng() % 256;
        std::vector<uint8_t> frame(len);
        for (auto& byte : frame) byte = static_cast<uint8_t>(rng());
        if (!frame.empty()) frame[0] = (rng() & 1u) ? 0x11 : frame[0];
        exercise(frame);
    }

    std::printf("test_fuzz: 400000 randomized inputs handled safely\n");
    return 0;
}
