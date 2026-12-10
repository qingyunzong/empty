#include "flac_verify/flac_verify.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <span>
#include <vector>

namespace {

using Bytes = std::vector<std::byte>;

std::byte b(std::uint8_t v) { return static_cast<std::byte>(v); }

void put_u8(Bytes& out, std::uint8_t v) { out.push_back(b(v)); }

void put_u16be(Bytes& out, std::uint16_t v) {
    out.push_back(b(static_cast<std::uint8_t>(v >> 8)));
    out.push_back(b(static_cast<std::uint8_t>(v & 0xFFU)));
}

void put_u24be(Bytes& out, std::uint32_t v) {
    out.push_back(b(static_cast<std::uint8_t>((v >> 16) & 0xFFU)));
    out.push_back(b(static_cast<std::uint8_t>((v >> 8) & 0xFFU)));
    out.push_back(b(static_cast<std::uint8_t>(v & 0xFFU)));
}

void put_u32be(Bytes& out, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(b(static_cast<std::uint8_t>((v >> shift) & 0xFFU)));
    }
}

void append_crc8(Bytes& header) {
    static constexpr std::array<std::uint8_t, 256> table = [] {
        std::array<std::uint8_t, 256> t{};
        for (std::uint16_t i = 0; i < 256; ++i) {
            std::uint8_t c = static_cast<std::uint8_t>(i);
            for (int bit = 0; bit < 8; ++bit) {
                c = static_cast<std::uint8_t>(
                    (c & 0x80U)
                        ? static_cast<std::uint8_t>((c << 1) ^ 7)
                        : static_cast<std::uint8_t>(c << 1));
            }
            t[i] = c;
        }
        return t;
    }();
    std::uint8_t crc = 0;
    for (const std::byte byte : header) {
        crc = table[static_cast<std::uint8_t>(
            crc ^ static_cast<std::uint8_t>(byte))];
    }
    put_u8(header, crc);
}

Bytes make_streaminfo(std::uint64_t total_samples) {
    Bytes body;
    put_u16be(body, 4096);
    put_u16be(body, 4096);
    put_u32be(body, 0);
    put_u32be(body, 0);
    const std::uint32_t packed =
        (44100U << 12) | (1U << 9) | (15U << 4) |
        static_cast<std::uint32_t>((total_samples >> 32) & 0xFU);
    put_u32be(body, packed);
    put_u32be(body,
              static_cast<std::uint32_t>(total_samples & 0xFFFFFFFFULL));
    body.resize(body.size() + 14, b(0));
    return body;
}

Bytes make_frame(std::uint64_t number) {
    Bytes frame;
    put_u16be(frame, 0xFFF8);
    // Skip the UTF-16 surrogate code-point window, which strict coded UTF-8
    // must reject; frame numbers themselves remain monotonically increasing.
    if (number >= 0xD800ULL) {
        number += 0x800ULL;
    }
    // Minimal-length coded UTF-8, valid across the full 36-bit FLAC range.
    struct Level { std::uint64_t max; std::uint8_t lead; std::uint8_t mask; };
    static constexpr Level levels[] = {
        {0x7FULL, 0x00U, 0x7FU},         {0x7FFULL, 0xC0U, 0x1FU},
        {0xFFFFULL, 0xE0U, 0x0FU},      {0x1FFFFFULL, 0xF0U, 0x07U},
        {0x3FFFFFFULL, 0xF8U, 0x03U},   {0x7FFFFFFFULL, 0xFCU, 0x01U},
        {0xFFFFFFFFFULL, 0xFEU, 0x01U},
    };
    int picked = 0;
    for (int i = 0; i < static_cast<int>(std::size(levels)); ++i) {
        if (number <= levels[i].max) {
            picked = i;
            break;
        }
    }
    if (picked == 0) {
        put_u8(frame, static_cast<std::uint8_t>(number));
    } else {
        const int extra = picked;
        Bytes tail;
        for (int i = 0; i < extra; ++i) {
            tail.push_back(b(static_cast<std::uint8_t>(
                0x80U | (number & 0x3FU))));
            number >>= 6;
        }
        put_u8(frame,
               static_cast<std::uint8_t>(levels[picked].lead |
                                         (number & levels[picked].mask)));
        for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
            frame.push_back(*it);
        }
    }
    put_u8(frame, 0xC9);
    put_u8(frame, 0x18); // 2 channels (code 1), 16-bit (code 4).
    append_crc8(frame);
    return frame;
}

} // namespace

int main() {
    constexpr std::size_t kBlockCount = 100'000;
    constexpr std::size_t kFrameCount = 100'000;
    constexpr std::uint64_t kTotalSamples =
        static_cast<std::uint64_t>(kFrameCount) * 4096ULL;

    Bytes stream;
    stream.reserve(kBlockCount * 4 + kFrameCount * 7 + 64);
    for (const char ch : {'f', 'L', 'a', 'C'}) {
        stream.push_back(static_cast<std::byte>(ch));
    }

    // First block: STREAMINFO (non-last).
    const Bytes info = make_streaminfo(kTotalSamples);
    stream.push_back(b(0x00));
    put_u24be(stream, static_cast<std::uint32_t>(info.size()));
    stream.insert(stream.end(), info.begin(), info.end());

    // 99,999 zero-length PADDING blocks; the final one terminates the chain,
    // giving 100,000 metadata blocks together with STREAMINFO.
    for (std::size_t i = 0; i < kBlockCount - 1; ++i) {
        const bool last = (i + 1 == kBlockCount - 1);
        stream.push_back(b(static_cast<std::uint8_t>(0x01 |
                                                     (last ? 0x80U : 0x00U))));
        put_u24be(stream, 0);
    }

    for (std::size_t i = 0; i < kFrameCount; ++i) {
        const Bytes frame = make_frame(i);
        stream.insert(stream.end(), frame.begin(), frame.end());
    }

    std::printf("synthetic stream: %zu blocks, %zu frames, %zu bytes\n",
                kBlockCount, kFrameCount, stream.size());

    flac_verify::Options options;
    // Frame numbers intentionally skip the surrogate window, so strict
    // 0,1,2,... sequencing is not applicable to this synthetic fixture.
    options.verify_frame_sequence = false;
    flac_verify::Report warmup = flac_verify::verify(std::span(stream), options);
    if (!warmup.valid || warmup.blocks.size() != kBlockCount ||
        warmup.frames.size() != kFrameCount) {
        std::fprintf(stderr, "benchmark fixture failed verification\n");
        if (const auto* error = warmup.first_error()) {
            std::fprintf(stderr, "first error code=%d offset=%llu\n",
                         static_cast<int>(error->code),
                         static_cast<unsigned long long>(error->offset));
        }
        return 1;
    }

    constexpr int kIterations = 25;
    double best = 1e9;
    double total = 0.0;
    for (int i = 0; i < kIterations; ++i) {
        const auto start = std::chrono::steady_clock::now();
        const flac_verify::Report report =
            flac_verify::verify(std::span(stream), options);
        const auto end = std::chrono::steady_clock::now();
        if (!report.valid) {
            std::fprintf(stderr, "iteration %d failed\n", i);
            return 1;
        }
        const double seconds =
            std::chrono::duration<double>(end - start).count();
        best = std::min(best, seconds);
        total += seconds;
    }

    const std::size_t report_bytes =
        options.max_blocks * sizeof(flac_verify::BlockInfo) +
        options.max_frames * sizeof(flac_verify::FrameInfo) +
        options.max_seek_points * sizeof(flac_verify::SeekPointInfo) +
        256 * sizeof(flac_verify::Error);

    std::printf("verify x%d: best=%.4f s mean=%.4f s (budget 0.07 s)\n",
                kIterations, best, total / kIterations);
    std::printf("worst-case report storage: %.2f MiB (limit 16 MiB)\n",
                static_cast<double>(report_bytes) / (1024.0 * 1024.0));

    return best < 0.07 ? 0 : 2;
}
