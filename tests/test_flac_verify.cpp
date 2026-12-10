#include "flac_verify/flac_verify.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <span>
#include <string_view>
#include <thread>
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

void put_u64be(Bytes& out, std::uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(b(static_cast<std::uint8_t>((v >> shift) & 0xFFU)));
    }
}

void put_u32le(Bytes& out, std::uint32_t v) {
    for (int shift = 0; shift <= 24; shift += 8) {
        out.push_back(b(static_cast<std::uint8_t>((v >> shift) & 0xFFU)));
    }
}

void put_marker(Bytes& out) {
    for (const char ch : {'f', 'L', 'a', 'C'}) {
        out.push_back(static_cast<std::byte>(ch));
    }
}

void put_meta_header(Bytes& out, std::uint8_t type, std::uint32_t length,
                     bool last) {
    put_u8(out, static_cast<std::uint8_t>(type | (last ? 0x80U : 0x00U)));
    put_u24be(out, length);
}

// 34-byte STREAMINFO: 4096 block size, 44.1 kHz, 2ch, 16-bit.
Bytes make_streaminfo(std::uint64_t total_samples = 0) {
    Bytes body;
    put_u16be(body, 4096);
    put_u16be(body, 4096);
    put_u32be(body, 0);
    put_u32be(body, 0);
    const std::uint32_t sample_rate = 44100;
    const std::uint32_t channels_m1 = 1;
    const std::uint32_t bps_m1 = 15;
    const std::uint32_t packed =
        (sample_rate << 12) | (channels_m1 << 9) | (bps_m1 << 4) |
        static_cast<std::uint32_t>((total_samples >> 32) & 0xFU);
    put_u32be(body, packed);
    put_u32be(body,
              static_cast<std::uint32_t>(total_samples & 0xFFFFFFFFULL));
    for (int i = 0; i < 14; ++i) {
        put_u8(body, 0);
    }
    assert(body.size() == 34);
    return body;
}

void put_coded_utf8(Bytes& out, std::uint64_t value) {
    if (value < 0x80) {
        put_u8(out, static_cast<std::uint8_t>(value));
        return;
    }
    int extra = 0;
    std::uint8_t lead = 0;
    std::uint8_t mask = 0;
    if (value < 0x800) {
        extra = 1; lead = 0xC0; mask = 0x1F;
    } else if (value < 0x10000) {
        extra = 2; lead = 0xE0; mask = 0x0F;
    } else if (value < 0x200000) {
        extra = 3; lead = 0xF0; mask = 0x07;
    } else if (value < 0x4000000) {
        extra = 4; lead = 0xF8; mask = 0x03;
    } else if (value < 0x80000000ULL) {
        extra = 5; lead = 0xFC; mask = 0x01;
    } else {
        extra = 6; lead = 0xFE; mask = 0x01;
    }
    Bytes tail;
    for (int i = 0; i < extra; ++i) {
        tail.push_back(
            b(static_cast<std::uint8_t>(0x80U | (value & 0x3FU))));
        value >>= 6;
    }
    put_u8(out, static_cast<std::uint8_t>(lead | (value & mask)));
    for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        out.push_back(*it);
    }
}

void append_crc8(Bytes& header) {
    const std::span<const std::byte> view(header.data(), header.size());
    std::uint8_t crc = 0;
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
    for (const std::byte byte : view) {
        crc = table[static_cast<std::uint8_t>(
            crc ^ static_cast<std::uint8_t>(byte))];
    }
    put_u8(header, crc);
}

// Minimal fixed-block-size frame header with a recomputed CRC-8.
Bytes make_frame(std::uint64_t frame_number) {
    Bytes out;
    put_u16be(out, 0xFFF8);
    put_coded_utf8(out, frame_number);
    put_u8(out, 0xC9); // block code 12 (4096), rate code 9 (44.1 kHz).
    put_u8(out, 0x18); // 2 channels (code 1), 16-bit (code 4), reserved bit 0.
    append_crc8(out);
    return out;
}

Bytes make_valid_stream(std::size_t frame_count,
                        std::uint64_t total_samples = 0) {
    Bytes out;
    put_marker(out);
    const Bytes info = make_streaminfo(total_samples);
    put_meta_header(out, 0, static_cast<std::uint32_t>(info.size()), true);
    out.insert(out.end(), info.begin(), info.end());
    for (std::size_t i = 0; i < frame_count; ++i) {
        const Bytes frame = make_frame(i);
        out.insert(out.end(), frame.begin(), frame.end());
    }
    return out;
}

int g_checks = 0;

void check(bool condition, std::string_view name) {
    ++g_checks;
    if (!condition) {
        std::fprintf(stderr, "FAILED: %.*s\n",
                     static_cast<int>(name.size()), name.data());
        std::abort();
    }
}

bool has_code(const flac_verify::Report& report,
              flac_verify::ErrorCode code) {
    for (const auto& error : report.errors) {
        if (error.code == code) {
            return true;
        }
    }
    return false;
}

} // namespace

int main() {
    using namespace flac_verify;

    // 1. Well-formed stream with contiguous frame headers.
    {
        const Bytes stream = make_valid_stream(4);
        const Report report = verify(std::span(stream));
        check(report.valid, "valid stream accepted");
        check(report.blocks.size() == 1, "one metadata block");
        check(report.frames.size() == 4, "four frames");
        check(report.frames[2].coded_number == 2, "frame number decoded");
        check(report.frames[0].block_size == 4096, "block size resolved");
        check(report.frames[0].sample_rate == 44100, "sample rate resolved");
        check(report.frames[0].channels == 2, "channels resolved");
        check(report.frames[0].bits_per_sample == 16, "bps resolved");
    }

    // 2. Truncated and bad marker.
    {
        const Bytes stream{b('f'), b('L'), b('a')};
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::truncated_stream),
              "truncated marker rejected");
    }
    {
        Bytes stream = make_valid_stream(1);
        stream[0] = b('X');
        const Report report = verify(std::span(stream));
        check(!report.valid && has_code(report, ErrorCode::bad_marker),
              "bad marker rejected");
    }

    // 3. STREAMINFO not first.
    {
        Bytes stream;
        put_marker(stream);
        put_meta_header(stream, 1, 0, false);
        const Bytes info = make_streaminfo();
        put_meta_header(stream, 0, static_cast<std::uint32_t>(info.size()),
                        true);
        stream.insert(stream.end(), info.begin(), info.end());
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::streaminfo_not_first),
              "streaminfo-not-first rejected");
    }

    // 4. Duplicate STREAMINFO.
    {
        Bytes stream;
        put_marker(stream);
        const Bytes info = make_streaminfo();
        put_meta_header(stream, 0, static_cast<std::uint32_t>(info.size()),
                        false);
        stream.insert(stream.end(), info.begin(), info.end());
        put_meta_header(stream, 0, static_cast<std::uint32_t>(info.size()),
                        true);
        stream.insert(stream.end(), info.begin(), info.end());
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::multiple_streaminfo),
              "duplicate streaminfo rejected");
    }

    // 5. Last-metadata flag never set.
    {
        Bytes stream;
        put_marker(stream);
        const Bytes info = make_streaminfo();
        put_meta_header(stream, 0, static_cast<std::uint32_t>(info.size()),
                        false);
        stream.insert(stream.end(), info.begin(), info.end());
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::no_last_metadata_flag),
              "missing last-metadata flag rejected");
    }

    // 6. Declared block length past end of stream.
    {
        Bytes stream;
        put_marker(stream);
        put_meta_header(stream, 0x80, 100, true);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::block_length_out_of_bounds),
              "oversized block rejected");
    }

    // 7. Invalid block type 127 and reserved types.
    {
        Bytes stream;
        put_marker(stream);
        const Bytes info = make_streaminfo();
        put_meta_header(stream, 0, static_cast<std::uint32_t>(info.size()),
                        false);
        stream.insert(stream.end(), info.begin(), info.end());
        put_meta_header(stream, 127, 0, true);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::invalid_block_type),
              "block type 127 rejected");
    }
    {
        Bytes stream;
        put_marker(stream);
        const Bytes info = make_streaminfo();
        put_meta_header(stream, 0, static_cast<std::uint32_t>(info.size()),
                        false);
        stream.insert(stream.end(), info.begin(), info.end());
        put_meta_header(stream, 42, 0, true);
        const Report lenient = verify(std::span(stream));
        check(!lenient.valid &&
                  !has_code(lenient, ErrorCode::reserved_block_type),
              "reserved type tolerated by default");
        Options strict;
        strict.reject_reserved_block_types = true;
        const Report strict_report = verify(std::span(stream), strict);
        check(!strict_report.valid &&
                  has_code(strict_report, ErrorCode::reserved_block_type),
              "reserved type rejected in strict mode");
    }

    // 8. Malformed STREAMINFO fields.
    {
        Bytes stream;
        put_marker(stream);
        Bytes info = make_streaminfo();
        info[0] = b(0x00); // min_block_size becomes 0, illegal per spec.
        info[1] = b(0x00);
        put_meta_header(stream, 0x80,
                        static_cast<std::uint32_t>(info.size()), true);
        stream.insert(stream.end(), info.begin(), info.end());
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::bad_streaminfo),
              "bad streaminfo rejected");
    }

    // Helper: marker + non-last STREAMINFO + last custom block + frames.
    const auto wrap_with_block = [&](std::uint8_t type, const Bytes& block,
                                     std::size_t frame_count = 3) {
        Bytes out;
        put_marker(out);
        const Bytes info = make_streaminfo();
        put_meta_header(out, 0, static_cast<std::uint32_t>(info.size()),
                        false);
        out.insert(out.end(), info.begin(), info.end());
        put_meta_header(out, static_cast<std::uint8_t>(type | 0x80U),
                        static_cast<std::uint32_t>(block.size()), true);
        out.insert(out.end(), block.begin(), block.end());
        for (std::size_t i = 0; i < frame_count; ++i) {
            const Bytes frame = make_frame(i);
            out.insert(out.end(), frame.begin(), frame.end());
        }
        return out;
    };
    // marker(4) + STREAMINFO header+body(38) + SEEKTABLE header(4) + body(36).
    const std::uint64_t first_frame_with_two_blocks = 4 + 38 + 4 + 36;

    // 9. Valid SEEKTABLE including a placeholder; monotonic entries accepted.
    {
        Bytes seek;
        put_u64be(seek, 0);
        put_u64be(seek, first_frame_with_two_blocks);
        put_u16be(seek, 4096);
        put_u64be(seek, 0xFFFFFFFFFFFFFFFFULL);
        put_u64be(seek, 0xFFFFFFFFFFFFFFFFULL);
        put_u16be(seek, 0);
        const Bytes stream = wrap_with_block(3, seek);
        const Report report = verify(std::span(stream));
        check(report.valid, "valid seektable accepted");
        check(report.seek_points.size() == 2 &&
                  report.seek_points[1].placeholder,
              "placeholder decoded");
    }

    // 10. Non-increasing sample numbers.
    {
        Bytes seek;
        put_u64be(seek, 7);
        put_u64be(seek, first_frame_with_two_blocks);
        put_u16be(seek, 4096);
        put_u64be(seek, 7);
        put_u64be(seek, first_frame_with_two_blocks);
        put_u16be(seek, 4096);
        const Bytes stream = wrap_with_block(3, seek);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report,
                           ErrorCode::seekpoint_sample_not_increasing),
              "non-increasing seek samples rejected");
    }

    // 11. Frame offset past end of file.
    {
        Bytes seek;
        put_u64be(seek, 0);
        put_u64be(seek, 0x7FFFFFFFFFFFFFFFULL);
        put_u16be(seek, 4096);
        const Bytes stream = wrap_with_block(3, seek);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report,
                           ErrorCode::seekpoint_offset_out_of_bounds),
              "seek offset past EOF rejected");
    }

    // 12. Inconsistent placeholder and offset landing in metadata.
    {
        Bytes seek;
        put_u64be(seek, 0xFFFFFFFFFFFFFFFFULL);
        put_u64be(seek, 123);
        put_u16be(seek, 1);
        const Bytes stream = wrap_with_block(3, seek);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::bad_seekpoint_placeholder),
              "half-placeholder rejected");
    }
    {
        Bytes seek;
        put_u64be(seek, 0);
        put_u64be(seek, 8);
        put_u16be(seek, 4096);
        const Bytes stream = wrap_with_block(3, seek);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report,
                           ErrorCode::seekpoint_offset_out_of_bounds),
              "seek offset into metadata rejected");
    }

    // 13. SEEKTABLE length not a multiple of 18.
    {
        Bytes seek(7, b(0));
        const Bytes stream = wrap_with_block(3, seek, 1);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::bad_seektable_length),
              "bad seektable length rejected");
    }

    // 14. Corrupted frame sync code.
    {
        Bytes stream = make_valid_stream(2);
        const std::size_t frame0 = 4 + 4 + 34;
        stream[frame0] = b(0xFE);
        const Report report = verify(std::span(stream));
        check(!report.valid, "bad frame sync makes stream invalid");
    }

    // 15. Bad frame CRC-8.
    {
        Bytes stream = make_valid_stream(2);
        const std::size_t frame0 = 4 + 4 + 34;
        stream[frame0 + 5] = b(
            static_cast<std::uint8_t>(stream[frame0 + 5]) ^ 0xFFU);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  (has_code(report, ErrorCode::bad_frame_crc8) ||
                   has_code(report, ErrorCode::frame_sync_lost)),
              "corrupted frame header rejected");
    }

    // 16. Reserved frame header bit set (CRC recomputed so only that rule fires).
    {
        Bytes stream = make_valid_stream(2);
        const std::size_t frame0 = 4 + 4 + 34;
        stream[frame0 + 4] = b(
            static_cast<std::uint8_t>(stream[frame0 + 4]) | 0x01U);
        Bytes header(stream.begin() +
                         static_cast<std::ptrdiff_t>(frame0),
                     stream.begin() +
                         static_cast<std::ptrdiff_t>(frame0 + 5));
        append_crc8(header);
        stream[frame0 + 5] = header[5];
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::bad_frame_reserved_bit),
              "reserved bit violation rejected");
    }

    // 17. Malformed coded UTF-8: lead byte promises continuation that is absent.
    {
        Bytes stream;
        put_marker(stream);
        const Bytes info = make_streaminfo();
        put_meta_header(stream, 0x80,
                        static_cast<std::uint32_t>(info.size()), true);
        stream.insert(stream.end(), info.begin(), info.end());
        put_u16be(stream, 0xFFF8);
        put_u8(stream, 0xC2); // Two-byte sequence with no continuation.
        put_u8(stream, 0xC9);
        put_u8(stream, 0x18);
        put_u8(stream, 0x00);
        const Report report = verify(std::span(stream));
        check(!report.valid, "truncated coded number rejected");
    }

    // 18. Overlong coded number and out-of-range field codes.
    {
        Bytes stream;
        put_marker(stream);
        const Bytes info = make_streaminfo();
        put_meta_header(stream, 0x80,
                        static_cast<std::uint32_t>(info.size()), true);
        stream.insert(stream.end(), info.begin(), info.end());
        put_u16be(stream, 0xFFF8);
        put_u8(stream, 0xC0);
        put_u8(stream, 0x80); // Overlong encoding of U+0000.
        put_u8(stream, 0xC9);
        put_u8(stream, 0x18);
        Bytes header(stream.begin() +
                         static_cast<std::ptrdiff_t>(4 + 4 + 34),
                     stream.end());
        append_crc8(header);
        stream.insert(stream.end(), header.begin() + 5, header.end());
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::bad_frame_coded_number),
              "overlong coded number rejected");
    }
    {
        Bytes stream = make_valid_stream(1);
        const std::size_t frame0 = 4 + 4 + 34;
        stream[frame0 + 3] = b(0x09); // Block size code 0 is illegal.
        Bytes header(stream.begin() +
                         static_cast<std::ptrdiff_t>(frame0),
                     stream.begin() +
                         static_cast<std::ptrdiff_t>(frame0 + 5));
        append_crc8(header);
        stream[frame0 + 5] = header[5];
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::bad_frame_field_code),
              "illegal block size code rejected");
    }

    // 19. Frame number out of sequence.
    {
        Bytes stream = make_valid_stream(3);
        const std::size_t frame1 = 4 + 4 + 34 + 6;
        stream[frame1 + 2] = b(0x05); // Frame 1 claims number 5.
        Bytes header(stream.begin() +
                         static_cast<std::ptrdiff_t>(frame1),
                     stream.begin() +
                         static_cast<std::ptrdiff_t>(frame1 + 5));
        append_crc8(header);
        stream[frame1 + 5] = header[5];
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report,
                           ErrorCode::frame_number_out_of_sequence),
              "frame sequence gap rejected");
    }

    // 20. Total samples mismatch.
    {
        Bytes stream = make_valid_stream(2, 999'999);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::total_samples_mismatch),
              "total samples mismatch rejected");
        const Bytes matching = make_valid_stream(2, 8192);
        const Report good = verify(std::span(matching));
        check(good.valid, "matching total samples accepted");
    }

    // 21. Malformed VORBIS_COMMENT, CUESHEET, PICTURE, APPLICATION.
    {
        Bytes comment;
        put_u32le(comment, 999); // Vendor length exceeds block.
        const Bytes stream = wrap_with_block(4, comment, 1);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::bad_vorbis_comment),
              "bad vorbis comment rejected");
    }
    {
        const Bytes cue(50, b(0)); // Shorter than fixed 139-byte header.
        const Bytes stream = wrap_with_block(5, cue, 1);
        const Report report = verify(std::span(stream));
        check(!report.valid && has_code(report, ErrorCode::bad_cuesheet),
              "bad cuesheet rejected");
    }
    {
        const Bytes pic(8, b(0xFF)); // Lengths claim huge embedded data.
        const Bytes stream = wrap_with_block(6, pic, 1);
        const Report report = verify(std::span(stream));
        check(!report.valid && has_code(report, ErrorCode::bad_picture),
              "bad picture rejected");
    }
    {
        const Bytes app(2, b(0)); // Fewer than 4 id bytes.
        const Bytes stream = wrap_with_block(2, app, 1);
        const Report report = verify(std::span(stream));
        check(!report.valid &&
                  has_code(report, ErrorCode::bad_application_block),
              "bad application block rejected");
    }

    // 22. Record cap enforcement.
    {
        const Bytes stream = make_valid_stream(8);
        Options capped;
        capped.max_frames = 3;
        const Report report = verify(std::span(stream), capped);
        check(!report.valid &&
                  has_code(report, ErrorCode::record_limit_exceeded),
              "frame cap enforced");
        check(report.frames.size() == 3, "frame cap bounds storage");
    }

    // 23. Concurrent verification of the same immutable buffer is race-free.
    {
        const Bytes stream = make_valid_stream(256);
        std::atomic<int> successes{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&] {
                for (int i = 0; i < 16; ++i) {
                    const Report report = verify(std::span(stream));
                    if (report.valid && report.frames.size() == 256) {
                        ++successes;
                    }
                }
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
        check(successes.load() == 8 * 16,
              "concurrent verifications agree");
    }

    // 24. Streaming scan_frames entry point.
    {
        const Bytes stream = make_valid_stream(3);
        StreamInfoFields info{};
        info.sample_rate = 44100;
        int visited = 0;
        const ScanResult result = scan_frames(
            std::span(stream), 4 + 4 + 34, info, {},
            [&](const FrameInfo&) { ++visited; });
        check(result.valid && result.frames_seen == 3 && visited == 3,
              "streaming frame scan works");
    }

    std::printf("all %d checks passed\n", g_checks);
}
