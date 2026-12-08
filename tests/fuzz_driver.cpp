#include "webpguard/webp_guard.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "riff_builder.hpp"

namespace {

std::uint32_t g_state = 0x12345678u;

std::uint32_t next_rand() {
    g_state ^= g_state << 13;
    g_state ^= g_state >> 17;
    g_state ^= g_state << 5;
    return g_state;
}

std::uint32_t rand_below(std::uint32_t bound) {
    return bound == 0 ? 0 : next_rand() % bound;
}

void mutate(std::vector<std::uint8_t>& buffer) {
    enum Mutation : std::uint32_t {
        kFlipBit = 0,
        kRandomByte,
        kTruncate,
        kInsert,
        kDelete,
        kDuplicateRegion,
        kShrinkChunkSize,
        kGrowChunkSize,
        kMutationCount
    };

    Mutation mutation = static_cast<Mutation>(rand_below(kMutationCount));
    if (buffer.empty()) {
        buffer.push_back(static_cast<std::uint8_t>(next_rand()));
        return;
    }

    switch (mutation) {
        case kFlipBit: {
            std::size_t index = rand_below(static_cast<std::uint32_t>(buffer.size()));
            buffer[index] ^= static_cast<std::uint8_t>(1u << rand_below(8));
            break;
        }
        case kRandomByte: {
            std::size_t index = rand_below(static_cast<std::uint32_t>(buffer.size()));
            buffer[index] = static_cast<std::uint8_t>(next_rand());
            break;
        }
        case kTruncate: {
            std::size_t keep = rand_below(static_cast<std::uint32_t>(buffer.size()) + 1);
            buffer.resize(keep);
            break;
        }
        case kInsert: {
            std::size_t index = rand_below(static_cast<std::uint32_t>(buffer.size()) + 1);
            buffer.insert(buffer.begin() + static_cast<std::ptrdiff_t>(index),
                          static_cast<std::uint8_t>(next_rand()));
            break;
        }
        case kDelete: {
            std::size_t index = rand_below(static_cast<std::uint32_t>(buffer.size()));
            buffer.erase(buffer.begin() + static_cast<std::ptrdiff_t>(index));
            break;
        }
        case kDuplicateRegion: {
            if (buffer.size() < 8) break;
            std::size_t start = rand_below(static_cast<std::uint32_t>(buffer.size() - 4));
            std::size_t length = 1 + rand_below(16);
            length = std::min(length, buffer.size() - start);
            buffer.insert(buffer.begin() + static_cast<std::ptrdiff_t>(start),
                          buffer.begin() + static_cast<std::ptrdiff_t>(start),
                          buffer.begin() + static_cast<std::ptrdiff_t>(start + length));
            break;
        }
        case kShrinkChunkSize:
        case kGrowChunkSize: {
            if (buffer.size() < 8) break;
            std::size_t candidate = 4 + rand_below(
                static_cast<std::uint32_t>(buffer.size() / 8 + 1)) * 8;
            if (candidate + 4 >= buffer.size()) break;
            std::uint32_t current = static_cast<std::uint32_t>(buffer[candidate]) |
                                    (static_cast<std::uint32_t>(buffer[candidate + 1]) << 8) |
                                    (static_cast<std::uint32_t>(buffer[candidate + 2]) << 16) |
                                    (static_cast<std::uint32_t>(buffer[candidate + 3]) << 24);
            if (mutation == kShrinkChunkSize) {
                current = current / 2;
            } else {
                current = current + 1 + rand_below(64);
            }
            buffer[candidate] = static_cast<std::uint8_t>(current & 0xffu);
            buffer[candidate + 1] = static_cast<std::uint8_t>((current >> 8) & 0xffu);
            buffer[candidate + 2] = static_cast<std::uint8_t>((current >> 16) & 0xffu);
            buffer[candidate + 3] = static_cast<std::uint8_t>((current >> 24) & 0xffu);
            break;
        }
        case kMutationCount:
            break;
    }

    if (buffer.size() > 4096) {
        buffer.resize(4096);
    }
}

std::vector<std::uint8_t> seed_sample() {
    namespace t = webpguard::test;
    std::vector<std::uint8_t> chunks;
    auto vp8x = t::chunk("VP8X", t::vp8x_body(0x12, 200, 100));
    auto anim = t::chunk("ANIM", t::anim_body(0xabcdef01u, 2));
    auto alph = t::chunk("ALPH", std::vector<std::uint8_t>{0});
    auto frame1 =
        t::chunk("ANMF", t::anmf_body(0, 0, 100, 100, 7, 0, t::vp8_body(100, 100)));
    auto frame2 =
        t::chunk("ANMF", t::anmf_body(100, 0, 100, 100, 9, 1,
                                      t::vp8l_body(100, 100), "VP8L"));
    for (const auto* part : {&vp8x, &anim, &alph, &frame1, &frame2}) {
        chunks.insert(chunks.end(), part->begin(), part->end());
    }
    return t::riff_wrap(chunks);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    webpguard::ParseOptions strict;
    webpguard::ParseResult strict_result = webpguard::parse_webp(data, size, strict);

    webpguard::ParseOptions relaxed;
    relaxed.reject_trailing_bytes = false;
    relaxed.reject_declared_truncation = false;
    relaxed.reject_unknown_chunks = false;
    relaxed.reject_reserved_bits = false;
    relaxed.require_vp8x_for_alph = false;
    relaxed.require_vp8x_for_iccp = false;
    relaxed.enforce_dimension_consistency = false;
    relaxed.max_canvas_pixels = 0;
    relaxed.max_frames = 0;
    webpguard::ParseResult relaxed_result = webpguard::parse_webp(data, size, relaxed);

    if (strict_result.error == webpguard::ParseError::kOk &&
        relaxed_result.error != webpguard::ParseError::kOk) {
        std::abort();
    }
    return 0;
}

int main(int argc, char** argv) {
    std::size_t iterations = 200000;
    if (argc >= 2) {
        iterations = static_cast<std::size_t>(std::strtoull(argv[1], nullptr, 10));
    }
    if (argc >= 3) {
        g_state = static_cast<std::uint32_t>(std::strtoul(argv[2], nullptr, 10));
    }

    std::vector<std::uint8_t> base = seed_sample();
    for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
        std::vector<std::uint8_t> sample = base;
        std::size_t rounds = 1 + rand_below(8);
        for (std::size_t round = 0; round < rounds; ++round) {
            mutate(sample);
        }
        LLVMFuzzerTestOneInput(sample.data(), sample.size());

        std::vector<std::uint8_t> empty_seed;
        for (std::uint8_t byte : base) {
            empty_seed.push_back(byte);
            if ((next_rand() & 7u) == 0) {
                LLVMFuzzerTestOneInput(empty_seed.data(), empty_seed.size());
            }
        }
    }
    std::printf("fuzz smoke completed: %zu iterations\n", iterations);
    return 0;
}
