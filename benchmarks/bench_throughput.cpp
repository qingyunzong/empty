// SPDX-License-Identifier: MIT
//
// Single-core throughput benchmark. Builds a large in-memory valid MRT
// snapshot (peer table + many RIB records with realistic attribute blobs),
// then times repeated validation passes and reports sustained MB/s.
#include "mrt_audit/mrt_audit.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;

void put_u8(Bytes& b, std::uint8_t v) { b.push_back(v); }
void put_u16(Bytes& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}
void put_u32(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 24));
    b.push_back(static_cast<std::uint8_t>(v >> 16));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}
void put_bytes(Bytes& b, std::size_t n, std::uint8_t fill = 0) {
    b.insert(b.end(), n, fill);
}

// A ~64-byte multi-attribute blob resembling a real full-table entry:
// ORIGIN, AS_PATH (4-byte ASNs), NEXT_HOP, MED, LOCAL_PREF, COMMUNITIES.
Bytes make_attributes() {
    Bytes a;
    put_u8(a, 0x40u); put_u8(a, 1u); put_u8(a, 1u); put_u8(a, 0u); // ORIGIN

    put_u8(a, 0x40u); put_u8(a, 2u); put_u8(a, 10u);               // AS_PATH
    put_u8(a, 2u); put_u8(a, 2u);                                  // seq of 2
    put_u32(a, 65001u); put_u32(a, 65002u);

    put_u8(a, 0x40u); put_u8(a, 3u); put_u8(a, 4u);                // NEXT_HOP
    put_u32(a, 0x0A000001u);

    put_u8(a, 0x80u); put_u8(a, 4u); put_u8(a, 4u);                // MED
    put_u32(a, 100u);

    put_u8(a, 0x40u); put_u8(a, 5u); put_u8(a, 4u);                // LOCAL_PREF
    put_u32(a, 200u);

    put_u8(a, 0xC0u); put_u8(a, 8u); put_u8(a, 8u);                // COMMUNITIES
    put_u32(a, 0x00010002u); put_u32(a, 0x00030004u);
    return a;
}

Bytes build_snapshot(std::size_t target_bytes) {
    Bytes out;
    // Peer table with 8 peers.
    {
        Bytes body;
        put_u32(body, 0x0A000001u);
        put_u16(body, 0);
        put_u32(body, 8u);
        for (std::uint32_t i = 0; i < 8u; ++i) {
            put_u8(body, 0x00u);
            put_u32(body, 0x0A000002u + i);
            put_u32(body, 0xC0A80000u + i);
        }
        put_u32(out, 1u); put_u16(out, 13u); put_u16(out, 1u);
        put_u32(out, static_cast<std::uint32_t>(body.size()));
        out.insert(out.end(), body.begin(), body.end());
    }
    const Bytes attrs = make_attributes();
    std::uint32_t seq = 0;
    while (out.size() < target_bytes) {
        Bytes body;
        put_u32(body, seq++);
        put_u8(body, 24u);
        put_bytes(body, 3);
        put_u16(body, 1u);       // one entry
        put_u16(body, seq % 8u); // peer index always in range
        put_u32(body, 7u);       // originated time
        put_u16(body, static_cast<std::uint16_t>(attrs.size()));
        body.insert(body.end(), attrs.begin(), attrs.end());
        put_u32(out, 2u); put_u16(out, 13u); put_u16(out, 2u);
        put_u32(out, static_cast<std::uint32_t>(body.size()));
        out.insert(out.end(), body.begin(), body.end());
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    const std::size_t target_mib = argc > 1 ? std::strtoul(argv[1], nullptr, 10)
                                            : 512u;
    const int passes = argc > 2 ? std::atoi(argv[2]) : 5;
    const std::size_t target_bytes = target_mib * 1024ull * 1024ull;

    const Bytes snapshot = build_snapshot(target_bytes);
    const mrt_audit::Result warm =
        mrt_audit::validate(snapshot.data(), snapshot.size());
    if (!warm.ok()) {
        std::fprintf(stderr, "benchmark snapshot invalid: %s\n",
                     mrt_audit::error_name(warm.error).data());
        return 2;
    }

    double best = 0.0;
    for (int i = 0; i < passes; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        const mrt_audit::Result r =
            mrt_audit::validate(snapshot.data(), snapshot.size());
        const auto t1 = std::chrono::steady_clock::now();
        if (!r.ok()) {
            std::fprintf(stderr, "validation failed during benchmark\n");
            return 2;
        }
        const double seconds =
            std::chrono::duration<double>(t1 - t0).count();
        const double mbps =
            (static_cast<double>(snapshot.size()) / (1024.0 * 1024.0)) / seconds;
        if (mbps > best) {
            best = mbps;
        }
    }

    std::printf("size=%llu MiB passes=%d best=%.1f MiB/s entries=%llu "
                "attrs=%llu\n",
                static_cast<unsigned long long>(snapshot.size() /
                                                (1024ull * 1024ull)),
                passes, best,
                static_cast<unsigned long long>(warm.stats.rib_entries),
                static_cast<unsigned long long>(warm.stats.path_attributes));
    // Requirement threshold: >= 800 MB/s (decimal MB used in the spec).
    const double best_mb_decimal = best * 1.048576; // MiB/s -> MB/s
    std::printf("best=%.1f MB/s (decimal) threshold=800 MB/s -> %s\n",
                best_mb_decimal, best_mb_decimal >= 800.0 ? "PASS" : "FAIL");
    return best_mb_decimal >= 800.0 ? 0 : 1;
}
