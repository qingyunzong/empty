// SPDX-License-Identifier: MIT
//
// Two safety harnesses in one binary:
//   1. concurrent validate() calls on shared and private buffers (thread
//      safety / reentrancy under malicious input);
//   2. randomized mutation fuzzing where every byte string must either
//      validate cleanly or report a bounded error without crashing.
// Built with -fsanitize=address,undefined this proves zero-UB/zero-leak on
// the exercised inputs. A deterministic PRNG keeps runs reproducible.
#include "mrt_audit/mrt_audit.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

std::uint32_t xorshift32(std::uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// Generate a random buffer biased toward MRT-looking structure: random length
// fields, type/subtype values and occasional ET markers.
std::vector<std::uint8_t> make_blob(std::uint32_t& rng, std::size_t cap) {
    std::vector<std::uint8_t> b;
    std::size_t target = xorshift32(rng) % (cap + 1);
    while (b.size() < target) {
        const std::size_t left = target - b.size();
        if (left < 12) {
            b.resize(target, static_cast<std::uint8_t>(xorshift32(rng)));
            break;
        }
        // Common header.
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<std::uint8_t>(xorshift32(rng)));
        }
        const std::uint16_t mrt_type =
            static_cast<std::uint16_t>(xorshift32(rng) % 20u);
        const std::uint16_t subtype =
            static_cast<std::uint16_t>(xorshift32(rng) % 24u);
        b.push_back(static_cast<std::uint8_t>(mrt_type >> 8));
        b.push_back(static_cast<std::uint8_t>(mrt_type & 0xFFu));
        b.push_back(static_cast<std::uint8_t>(subtype >> 8));
        b.push_back(static_cast<std::uint8_t>(subtype & 0xFFu));
        // Length sometimes exceeds remaining bytes to trigger boundary errors.
        const bool overrun = (xorshift32(rng) & 7u) == 0u;
        const std::uint32_t remaining_cap =
            static_cast<std::uint32_t>(left - 12u);
        const std::uint32_t length =
            overrun ? remaining_cap + 1u + (xorshift32(rng) % 64u)
                    : xorshift32(rng) % (remaining_cap + 1u);
        b.push_back(static_cast<std::uint8_t>(length >> 24));
        b.push_back(static_cast<std::uint8_t>(length >> 16));
        b.push_back(static_cast<std::uint8_t>(length >> 8));
        b.push_back(static_cast<std::uint8_t>(length & 0xFFu));
        const std::size_t take =
            std::min<std::size_t>(length, left - 12u);
        for (std::size_t i = 0; i < take; ++i) {
            b.push_back(static_cast<std::uint8_t>(xorshift32(rng)));
        }
        if (overrun) {
            break; // parser will stop at the bad record anyway
        }
    }
    return b;
}

bool run_fuzz(std::uint32_t seed, int iterations, std::size_t cap) {
    std::uint32_t rng = seed;
    for (int i = 0; i < iterations; ++i) {
        std::vector<std::uint8_t> blob = make_blob(rng, cap);
        // Random in-place mutation to stress partial structures.
        if (!blob.empty()) {
            const std::size_t mutations = xorshift32(rng) % 4u;
            for (std::size_t m = 0; m < mutations; ++m) {
                const std::size_t pos =
                    xorshift32(rng) % blob.size();
                blob[pos] = static_cast<std::uint8_t>(xorshift32(rng));
            }
        }
        const mrt_audit::Result r =
            mrt_audit::validate(blob.data(), blob.size());
        // Any outcome is acceptable as long as it returns (no crash/UB);
        // bytes_scanned must equal input size even on failure.
        if (r.stats.bytes_scanned != blob.size()) {
            std::printf("FAIL bytes_scanned mismatch seed=%u iter=%d\n", seed,
                        i);
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    constexpr int kThreads = 8;
    constexpr int kIterations = 20000;
    constexpr std::size_t kCap = 4096;

    // --- Shared read-only snapshot exercised concurrently ------------------
    std::uint32_t seed_rng = 0x12345678u;
    const std::vector<std::uint8_t> shared =
        make_blob(seed_rng, kCap);
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < 2000; ++i) {
                const mrt_audit::Result r =
                    mrt_audit::validate(shared.data(), shared.size());
                if (r.stats.bytes_scanned != shared.size()) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    if (failures.load() != 0) {
        std::printf("FAIL concurrency shared-buffer\n");
        return 1;
    }
    std::printf("ok   concurrent shared-buffer validation (%d threads)\n",
                kThreads);

    // --- Per-thread private randomized fuzzing -----------------------------
    std::vector<std::thread> fuzzers;
    std::atomic<bool> ok{true};
    for (int t = 0; t < kThreads; ++t) {
        fuzzers.emplace_back([&, t]() {
            const std::uint32_t seed =
                static_cast<std::uint32_t>(0xA5A50000u + t * 7919u);
            if (!run_fuzz(seed, kIterations, kCap)) {
                ok.store(false);
            }
        });
    }
    for (auto& w : fuzzers) {
        w.join();
    }
    if (!ok.load()) {
        std::printf("FAIL randomized fuzz\n");
        return 1;
    }
    std::printf("ok   randomized fuzz: %d threads x %d blobs, no crash/UB\n",
                kThreads, kIterations);
    return 0;
}

// libFuzzer / AFL-compatible entry point. Build with
// -DMRT_AUDIT_LIBFUZZER=1 -fsanitize=fuzzer to link a fuzzing engine; here it
// only needs the same bounded-validate guarantee on arbitrary input.
#ifdef MRT_AUDIT_LIBFUZZER
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const mrt_audit::Result r = mrt_audit::validate(data, size);
    if (r.stats.bytes_scanned != size) {
        std::abort();
    }
    return 0;
}
#endif
