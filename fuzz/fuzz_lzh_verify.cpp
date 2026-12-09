#include "lzh_verify/lzh_verify.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

namespace {

using Byte = std::byte;

void exercise(const std::uint8_t* data, std::size_t size) {
    std::span<const Byte> span(reinterpret_cast<const Byte*>(data), size);
    // Every flag combination that relaxes parsing must remain memory-safe.
    const std::uint32_t masks[] = {
        lzh_verify::kFlagNone,
        lzh_verify::kFlagAllowUnknownMethods,
        lzh_verify::kFlagAllowTrailingBytes,
        lzh_verify::kFlagRelaxReservedByte,
        lzh_verify::kFlagVerifyStoredCrc,
        lzh_verify::kFlagAllowUnknownMethods |
            lzh_verify::kFlagVerifyStoredCrc,
    };
    for (std::uint32_t flags : masks) {
        lzh_verify::VerifyResult vr =
            lzh_verify::verify_archive(span, flags);
        (void)vr;
        if (size != 0) {
            lzh_verify::ParseResult pr =
                lzh_verify::parse_header(span, size, 0, flags);
            (void)pr;
        }
    }
    volatile std::uint16_t crc_sink = lzh_verify::crc16(span);
    volatile std::uint8_t sum_sink = lzh_verify::checksum8(span);
    (void)crc_sink;
    (void)sum_sink;
}

}  // namespace

#if defined(LZH_LIBFUZZER)
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    exercise(data, size);
    return 0;
}
#else
int main(int argc, char** argv) {
    std::size_t iterations = 200000;
    if (argc > 1) {
        iterations = std::strtoull(argv[1], nullptr, 10);
    }
    std::mt19937_64 rng(0xC0FFEE);
    std::uniform_int_distribution<int> byte_dist(0, 255);
    std::uniform_int_distribution<std::size_t> len_dist(0, 512);
    std::vector<std::uint8_t> blob;
    for (std::size_t i = 0; i < iterations; ++i) {
        blob.resize(len_dist(rng));
        for (auto& b : blob) {
            b = static_cast<std::uint8_t>(byte_dist(rng));
        }
        exercise(blob.data(), blob.size());
    }
    std::printf("fuzz: %zu iterations completed without fault\n", iterations);
    return 0;
}
#endif
