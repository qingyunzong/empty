#include "lzh_verify/lzh_verify.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <random>
#include <vector>

namespace {

using Byte = std::byte;

double seconds_since(
    std::chrono::steady_clock::time_point start) {
    std::chrono::duration<double> elapsed =
        std::chrono::steady_clock::now() - start;
    return elapsed.count();
}

}  // namespace

int main() {
    constexpr std::size_t kPayload = 256ull * 1024ull * 1024ull;
    std::vector<Byte> payload(kPayload);
    std::mt19937 rng(42);
    for (auto& b : payload) {
        b = static_cast<Byte>(rng() & 0xFF);
    }

    // CRC-16/ARC raw throughput over the full buffer (single core).
    auto t0 = std::chrono::steady_clock::now();
    volatile std::uint16_t sink = lzh_verify::crc16(payload);
    double crc_seconds = seconds_since(t0);
    (void)sink;

    // Build one giant stored (-lh0-) entry and run the complete verifier,
    // which must parse the header and CRC every packed byte.
    const std::string name = "BIG.BIN";
    // Level 0 packed size is 16-bit, so chain many 64 KiB stored entries to
    // cover the full buffer; every packed byte is still CRC-checked.
    // Level 0 packed size is a 16-bit field, so each slice stays under 65536.
    constexpr std::size_t kSlice = 60u * 1024u;
    const std::size_t entry_count =
        (kPayload + kSlice - 1) / kSlice;
    const std::uint8_t nlen = static_cast<std::uint8_t>(name.size());
    const std::uint8_t hsize =
        static_cast<std::uint8_t>(21 + name.size() + 2);
    const std::size_t header_total = 2u + hsize;
    std::vector<Byte> archive(header_total * entry_count + kPayload);

    auto emit_header = [&](std::size_t at, std::size_t slice_len) {
        auto p8 = [&](std::size_t off, std::uint8_t v) {
            archive[at + off] = static_cast<Byte>(v);
        };
        auto p16 = [&](std::size_t off, std::uint16_t v) {
            archive[at + off] = static_cast<Byte>(v & 0xFF);
            archive[at + off + 1] = static_cast<Byte>(v >> 8);
        };
        auto p32 = [&](std::size_t off, std::uint32_t v) {
            for (int i = 0; i < 4; ++i) {
                archive[at + off + i] =
                    static_cast<Byte>(v >> (8 * i));
            }
        };
        p8(0, hsize);
        const char* method = "-lh0-";
        for (int i = 0; i < 5; ++i) {
            p8(2 + i, static_cast<std::uint8_t>(method[i]));
        }
        p16(7, static_cast<std::uint16_t>(slice_len));
        p32(9, static_cast<std::uint32_t>(slice_len));
        p32(13, 0);
        p8(17, 0x20);
        p16(18, 0);  // data CRC patched after payload is laid down
        p8(20, 0);
        p8(21, nlen);
        for (std::size_t i = 0; i < name.size(); ++i) {
            p8(22 + i, static_cast<std::uint8_t>(name[i]));
        }
        const std::size_t name_end = 22 + name.size();
        p16(name_end, 0);  // no extended area
        const std::size_t checksum_pos = name_end + 2;
        std::uint32_t sum = 0;
        for (std::size_t i = 2; i < checksum_pos; ++i) {
            sum += static_cast<std::uint8_t>(archive[at + i]);
        }
        p8(checksum_pos, static_cast<std::uint8_t>(sum));
    };

    // Lay out headers and interleave their packed slices contiguously.
    std::size_t cursor = 0;
    std::size_t payload_cursor = 0;
    for (std::size_t e = 0; e < entry_count; ++e) {
        const std::size_t slice_len =
            std::min(kSlice, kPayload - payload_cursor);
        emit_header(cursor, slice_len);
        std::memcpy(archive.data() + cursor + header_total,
                    payload.data() + payload_cursor, slice_len);
        // Patch the per-entry data CRC now that payload bytes are in place.
        const std::uint16_t data_crc = lzh_verify::crc16(std::span<const Byte>(
            archive.data() + cursor + header_total, slice_len));
        archive[cursor + 18] = static_cast<Byte>(data_crc & 0xFF);
        archive[cursor + 19] = static_cast<Byte>(data_crc >> 8);
        // Recompute header checksum (CRC field participates in the sum).
        std::uint32_t sum = 0;
        const std::size_t checksum_pos = (22 + name.size()) + 2;
        for (std::size_t i = 2; i < checksum_pos; ++i) {
            sum += static_cast<std::uint8_t>(archive[cursor + i]);
        }
        archive[cursor + checksum_pos] = static_cast<Byte>(sum);
        payload_cursor += slice_len;
        cursor += header_total + slice_len;
    }
    archive.resize(cursor);

    auto t1 = std::chrono::steady_clock::now();
    lzh_verify::VerifyResult vr = lzh_verify::verify_archive(
        archive, lzh_verify::kFlagVerifyStoredCrc);
    double verify_seconds = seconds_since(t1);
    if (vr.error != lzh_verify::ErrorCode::kOk) {
        std::fprintf(stderr, "verifier failed: %s\n",
                     lzh_verify::error_message(vr.error));
        return 1;
    }

    const double mb = 1024.0 * 1024.0;
    std::printf("CRC-16/ARC throughput : %8.1f MiB/s (%zu bytes, %.3f s)\n",
                kPayload / mb / crc_seconds, kPayload, crc_seconds);
    const double verify_rate = archive.size() / mb / verify_seconds;
    std::printf("Full verify throughput: %8.1f MiB/s (%zu bytes, %zu entries, %.3f s)\n",
                verify_rate, archive.size(), vr.entries, verify_seconds);
    std::printf("Required target       : %8.1f MiB/s\n", 800.0);
    return verify_rate >= 800.0 ? 0 : 2;
}
