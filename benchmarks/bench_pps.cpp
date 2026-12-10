// SPDX-License-Identifier: MIT
// Single-core throughput benchmark for the PPPoE parser.

#include "pppoe/pppoe.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <vector>

#include "../tests/frame_builder.hpp"

using namespace pppoe;
using namespace pppoe_test;

namespace {

struct Sample {
    std::vector<uint8_t> frame;
    bool expect_ok;
};

std::vector<Sample> make_corpus() {
    std::vector<Sample> corpus;

    const std::vector<TagSpec> padi_tags{
        TagSpec::service_name({}),
        TagSpec::host_uniq({0xDE, 0xAD, 0xBE, 0xEF}),
        TagSpec::ac_cookie({1, 2, 3, 4, 5, 6}),
        TagSpec::eol()};
    PppoeFrameBuilder padi;
    padi.set_code(0x09).tags(padi_tags);
    corpus.push_back({padi.build(), true});

    const std::vector<TagSpec> pado_tags{
        TagSpec::service_name({}),
        TagSpec{0x0102, {0x62, 0x72, 0x61, 0x73}},  // AC-Name
        TagSpec::ac_cookie({9, 8, 7, 6}),
        TagSpec::eol()};
    PppoeFrameBuilder pado;
    pado.set_code(0x07).tags(pado_tags);
    corpus.push_back({pado.build(), true});

    PppoeFrameBuilder padr;
    padr.set_code(0x19).tags(padi_tags);
    corpus.push_back({padr.build(), true});

    PppoeFrameBuilder pads;
    pads.set_code(0x65).set_session_id(0x1234).tags(padi_tags);
    corpus.push_back({pads.build(), true});

    PppoeFrameBuilder padt;
    padt.set_code(0xA7).set_session_id(0x1234)
        .tags({TagSpec::eol()});
    corpus.push_back({padt.build(), true});

    PppoeFrameBuilder session;
    session.set_code(0x00).set_session_id(0x1234)
        .raw_payload({0xC0, 0x21, 0x01, 0x01, 0x00, 0x0A,
                      0x01, 0x02, 0x03, 0x04});
    corpus.push_back({session.build(), true});

    // Malformed samples: the parser must reject them at full speed.
    PppoeFrameBuilder bad_length;
    bad_length.set_code(0x09).tags(padi_tags).force_length(0x0FFF);
    corpus.push_back({bad_length.build(), false});

    PppoeFrameBuilder bad_tag;
    std::vector<uint8_t> evil;
    put_be16(evil, 0x0104);
    put_be16(evil, 0x0040);
    evil.insert(evil.end(), {1, 2});
    bad_tag.set_code(0x07).raw_payload(std::move(evil));
    corpus.push_back({bad_tag.build(), false});

    return corpus;
}

template <typename Fn>
double run_benchmark(const char* name, const std::vector<Sample>& corpus,
                     Fn parse, int iterations) {
    std::uint64_t checksum = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < iterations; ++i) {
        const Sample& sample = corpus[i % corpus.size()];
        ParseResult result = parse(sample);
        checksum += static_cast<std::uint64_t>(result.status) +
                    result.packet.tag_count + result.packet.session_id;
    }
    const auto end = std::chrono::steady_clock::now();
    const double seconds =
        std::chrono::duration<double>(end - start).count();
    const double pps = iterations / seconds;
    std::printf("  %-28s %12.0f frames/s  (%.3f s, checksum %llu)\n",
                name, pps, seconds,
                static_cast<unsigned long long>(checksum));
    return pps;
}

}  // namespace

int main() {
    const auto corpus = make_corpus();
    std::vector<Sample> ether_corpus;
    ether_corpus.reserve(corpus.size());
    for (const auto& sample : corpus) {
        const uint16_t ethertype = sample.expect_ok &&
                                           sample.frame[1] == 0x00
                                       ? 0x8865
                                       : 0x8863;
        ether_corpus.push_back(
            {wrap_ethernet(sample.frame, ethertype), sample.expect_ok});
    }

    constexpr int kIterations = 8'000'000;
    std::printf("PPPoE parser single-core benchmark (%d frames, %d "
                "iterations):\n",
                static_cast<int>(corpus.size()), kIterations);

    const double bare_pps = run_benchmark(
        "parse_pppoe (bare)", corpus,
        [](const Sample& s) { return parse_pppoe(s.frame); },
        kIterations);

    EthernetParseOptions options;
    const double ether_pps = run_benchmark(
        "parse_ethernet (untagged)", ether_corpus,
        [&](const Sample& s) { return parse_ethernet(s.frame, options); },
        kIterations);

    options.vlan_mode = VlanMode::SingleTag;
    std::vector<Sample> vlan_corpus;
    for (const auto& sample : ether_corpus) {
        std::vector<uint8_t> inner(sample.frame.begin() + 14,
                                   sample.frame.end());
        vlan_corpus.push_back(
            {wrap_ethernet(inner, sample.frame[12] << 8 |
                                       sample.frame[13],
                           {0x8100}),
             sample.expect_ok});
    }
    const double vlan_pps = run_benchmark(
        "parse_ethernet (802.1Q)", vlan_corpus,
        [&](const Sample& s) { return parse_ethernet(s.frame, options); },
        kIterations);

    constexpr double kTarget = 600'000.0;
    const bool met = bare_pps >= kTarget && ether_pps >= kTarget &&
                     vlan_pps >= kTarget;
    std::printf("target: %.0f frames/s -> %s\n", kTarget,
                met ? "PASS" : "FAIL");
    return met ? 0 : 1;
}
