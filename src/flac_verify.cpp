#include "flac_verify/flac_verify.hpp"

#include <array>
#include <limits>

namespace flac_verify {
namespace {

constexpr std::array<std::byte, 4> kFlacMarker{
    std::byte{'f'}, std::byte{'L'}, std::byte{'a'}, std::byte{'C'}};
constexpr std::uint64_t kPlaceholder = 0xFFFFFFFFFFFFFFFFULL;
constexpr std::uint64_t kMax36Bit = (1ULL << 36) - 1;

class Cursor {
public:
    Cursor(std::span<const std::byte> data, std::uint64_t base = 0)
        : data_(data), base_(base) {}

    [[nodiscard]] std::size_t size() const noexcept { return data_.size(); }
    [[nodiscard]] std::uint64_t absolute(std::size_t pos) const noexcept { return base_ + pos; }
    [[nodiscard]] bool fits(std::size_t pos, std::size_t count) const noexcept {
        return count <= data_.size() - pos;
    }

    [[nodiscard]] std::uint8_t u8(std::size_t pos) const noexcept {
        return static_cast<std::uint8_t>(data_[pos]);
    }

    [[nodiscard]] std::uint16_t u16be(std::size_t pos) const noexcept {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(u8(pos)) << 8) |
                                          static_cast<std::uint16_t>(u8(pos + 1)));
    }

    [[nodiscard]] std::uint32_t u24be(std::size_t pos) const noexcept {
        return (static_cast<std::uint32_t>(u8(pos)) << 16) |
               (static_cast<std::uint32_t>(u8(pos + 1)) << 8) |
               static_cast<std::uint32_t>(u8(pos + 2));
    }

    [[nodiscard]] std::uint32_t u32be(std::size_t pos) const noexcept {
        return (static_cast<std::uint32_t>(u8(pos)) << 24) |
               (static_cast<std::uint32_t>(u8(pos + 1)) << 16) |
               (static_cast<std::uint32_t>(u8(pos + 2)) << 8) |
               static_cast<std::uint32_t>(u8(pos + 3));
    }

    [[nodiscard]] std::uint32_t u32le(std::size_t pos) const noexcept {
        return static_cast<std::uint32_t>(u8(pos)) |
               (static_cast<std::uint32_t>(u8(pos + 1)) << 8) |
               (static_cast<std::uint32_t>(u8(pos + 2)) << 16) |
               (static_cast<std::uint32_t>(u8(pos + 3)) << 24);
    }

    [[nodiscard]] std::uint64_t u64be(std::size_t pos) const noexcept {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            value = (value << 8) | static_cast<std::uint64_t>(u8(pos + i));
        }
        return value;
    }

private:
    std::span<const std::byte> data_;
    std::uint64_t base_;
};

// CRC-8, polynomial x^8 + x^2 + x + 1 (0x07), initial value 0, no reflection/xorout.
[[nodiscard]] constexpr std::array<std::uint8_t, 256> make_crc8_table() {
    std::array<std::uint8_t, 256> table{};
    for (std::uint16_t i = 0; i < 256; ++i) {
        std::uint8_t crc = static_cast<std::uint8_t>(i);
        for (int bit = 0; bit < 8; ++bit) {
            crc = static_cast<std::uint8_t>((crc & 0x80U)
                                                ? static_cast<std::uint8_t>((crc << 1) ^ 0x07U)
                                                : static_cast<std::uint8_t>(crc << 1));
        }
        table[i] = crc;
    }
    return table;
}

constexpr auto kCrc8Table = make_crc8_table();

[[nodiscard]] std::uint8_t crc8(std::span<const std::byte> bytes) noexcept {
    std::uint8_t crc = 0;
    for (const std::byte b : bytes) {
        crc = kCrc8Table[static_cast<std::uint8_t>(crc ^ static_cast<std::uint8_t>(b))];
    }
    return crc;
}

void add_error(std::vector<Error>& errors, ErrorCode code, std::uint64_t offset) {
    errors.push_back(Error{code, offset});
}

// ---------------------------------------------------------------------------
// Metadata block body validators
// ---------------------------------------------------------------------------

bool validate_streaminfo(std::span<const std::byte> body,
                         std::uint64_t base,
                         StreamInfoFields& out,
                         std::vector<Error>& errors) {
    if (body.size() != 34) {
        add_error(errors, ErrorCode::bad_streaminfo, base);
        return false;
    }
    const Cursor c(body, base);
    out.min_block_size = c.u16be(0);
    out.max_block_size = c.u16be(2);
    out.min_frame_size = c.u32be(4);
    out.max_frame_size = c.u32be(8);
    // 20 bits sample rate (10..12), 3 bits channels-1 (12..13), 5 bits bps-1
    // (13..14), 36 bits total samples (14..17).
    const std::uint32_t packed = (static_cast<std::uint32_t>(c.u8(12)) << 24) |
                                 (static_cast<std::uint32_t>(c.u8(13)) << 16) |
                                 (static_cast<std::uint32_t>(c.u8(14)) << 8) |
                                 static_cast<std::uint32_t>(c.u8(15));
    out.sample_rate = packed >> 12;
    out.channels_minus_one = static_cast<std::uint8_t>((packed >> 9) & 0x7U);
    out.bits_per_sample_minus_one = static_cast<std::uint8_t>((packed >> 4) & 0x1FU);
    const std::uint64_t tail =
        (static_cast<std::uint64_t>(packed & 0xFU) << 32) |
        (static_cast<std::uint64_t>(c.u8(16)) << 24) |
        (static_cast<std::uint64_t>(c.u8(17)) << 16) |
        (static_cast<std::uint64_t>(c.u8(18)) << 8) |
        static_cast<std::uint64_t>(c.u8(19));
    out.total_samples = tail;

    bool ok = true;
    const auto fail = [&] {
        ok = false;
        add_error(errors, ErrorCode::bad_streaminfo, base);
    };
    if (out.min_block_size < 16 || out.max_block_size < out.min_block_size) {
        fail();
    }
    if (out.min_frame_size != 0 && out.max_frame_size != 0 &&
        out.min_frame_size > out.max_frame_size) {
        fail();
    }
    if (out.sample_rate == 0 || out.sample_rate > 655'350U) {
        fail();
    }
    if (out.channels_minus_one > 7U) {
        fail();
    }
    switch (out.bits_per_sample_minus_one) {
    case 7:   // 8 bits
    case 11:  // 12 bits
    case 15:  // 16 bits
    case 19:  // 20 bits
    case 23:  // 24 bits
    case 31:  // 32 bits
        break;
    default:
        fail();
        break;
    }
    if (out.total_samples > kMax36Bit) {
        fail();
    }
    return ok;
}

bool validate_application(std::span<const std::byte> body,
                          std::uint64_t base,
                          std::vector<Error>& errors) {
    if (body.size() < 4) {
        add_error(errors, ErrorCode::bad_application_block, base);
        return false;
    }
    return true;
}

bool validate_vorbis_comment(std::span<const std::byte> body,
                             std::uint64_t base,
                             std::vector<Error>& errors) {
    const Cursor c(body, base);
    std::size_t pos = 0;
    if (!c.fits(pos, 4)) {
        add_error(errors, ErrorCode::bad_vorbis_comment, base);
        return false;
    }
    const std::uint32_t vendor_len = c.u32le(pos);
    pos += 4;
    if (!c.fits(pos, vendor_len) || !c.fits(pos + vendor_len, 4)) {
        add_error(errors, ErrorCode::bad_vorbis_comment, base);
        return false;
    }
    pos += vendor_len;
    const std::uint32_t comment_count = c.u32le(pos);
    pos += 4;
    for (std::uint32_t i = 0; i < comment_count; ++i) {
        if (!c.fits(pos, 4)) {
            add_error(errors, ErrorCode::bad_vorbis_comment, c.absolute(pos));
            return false;
        }
        const std::uint32_t comment_len = c.u32le(pos);
        pos += 4;
        if (!c.fits(pos, comment_len)) {
            add_error(errors, ErrorCode::bad_vorbis_comment, c.absolute(pos));
            return false;
        }
        pos += comment_len;
    }
    if (pos != body.size()) {
        add_error(errors, ErrorCode::bad_vorbis_comment, base);
        return false;
    }
    return true;
}

bool validate_cuesheet(std::span<const std::byte> body,
                       std::uint64_t base,
                       std::vector<Error>& errors) {
    const Cursor c(body, base);
    if (!c.fits(0, 139)) {
        add_error(errors, ErrorCode::bad_cuesheet, base);
        return false;
    }
    if (c.u8(137) != 0) { // Reserved byte must be zero.
        add_error(errors, ErrorCode::bad_cuesheet, base + 137);
        return false;
    }
    const std::uint8_t track_count = c.u8(138);
    std::size_t pos = 139;
    for (std::uint8_t t = 0; t < track_count; ++t) {
        if (!c.fits(pos, 24)) {
            add_error(errors, ErrorCode::bad_cuesheet, c.absolute(pos));
            return false;
        }
        if (c.u8(pos + 21) != 0) { // Track reserved byte.
            add_error(errors, ErrorCode::bad_cuesheet, c.absolute(pos + 21));
            return false;
        }
        const std::uint8_t index_count = c.u8(pos + 23);
        pos += 24;
        if (!c.fits(pos, static_cast<std::size_t>(index_count) * 9U)) {
            add_error(errors, ErrorCode::bad_cuesheet, c.absolute(pos));
            return false;
        }
        pos += static_cast<std::size_t>(index_count) * 9U;
    }
    if (pos != body.size()) {
        add_error(errors, ErrorCode::bad_cuesheet, base);
        return false;
    }
    return true;
}

bool validate_picture(std::span<const std::byte> body,
                      std::uint64_t base,
                      std::vector<Error>& errors) {
    const Cursor c(body, base);
    std::size_t pos = 0;
    const auto take32 = [&](std::uint32_t& out) -> bool {
        if (!c.fits(pos, 4)) {
            return false;
        }
        out = c.u32be(pos);
        pos += 4;
        return true;
    };
    std::uint32_t picture_type = 0;
    std::uint32_t mime_len = 0;
    std::uint32_t desc_len = 0;
    std::uint32_t data_len = 0;
    std::uint32_t dummy = 0;
    if (!take32(picture_type) || !take32(mime_len) || !c.fits(pos, mime_len)) {
        add_error(errors, ErrorCode::bad_picture, base);
        return false;
    }
    pos += mime_len;
    if (!take32(desc_len) || !c.fits(pos, desc_len)) {
        add_error(errors, ErrorCode::bad_picture, base);
        return false;
    }
    pos += desc_len;
    for (int i = 0; i < 4; ++i) { // Width, height, depth, colours used.
        if (!take32(dummy)) {
            add_error(errors, ErrorCode::bad_picture, base);
            return false;
        }
    }
    if (!take32(data_len) || !c.fits(pos, data_len)) {
        add_error(errors, ErrorCode::bad_picture, base);
        return false;
    }
    pos += data_len;
    if (pos != body.size()) {
        add_error(errors, ErrorCode::bad_picture, base);
        return false;
    }
    return true;
}

bool validate_seektable(std::span<const std::byte> body,
                        std::uint64_t body_base,
                        const Options& options,
                        std::vector<SeekPointInfo>& seek_points,
                        std::vector<Error>& errors) {
    if (body.empty() || body.size() % 18 != 0) {
        add_error(errors, ErrorCode::bad_seektable_length, body_base);
        return false;
    }
    const Cursor c(body, body_base);
    bool ok = true;
    bool have_previous = false;
    std::uint64_t previous_sample = 0;
    const std::size_t count = body.size() / 18;
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t p = i * 18;
        const std::uint64_t sample_number = c.u64be(p);
        const std::uint64_t frame_offset = c.u64be(p + 8);
        const std::uint16_t frame_samples = c.u16be(p + 16);
        const bool placeholder =
            (sample_number == kPlaceholder && frame_offset == kPlaceholder);
        SeekPointInfo point{sample_number, frame_offset, frame_samples, placeholder};

        if (sample_number == kPlaceholder || frame_offset == kPlaceholder) {
            if (!placeholder || frame_samples != 0) {
                add_error(errors, ErrorCode::bad_seekpoint_placeholder, c.absolute(p));
                ok = false;
            }
        } else {
            if (have_previous && sample_number <= previous_sample) {
                add_error(errors, ErrorCode::seekpoint_sample_not_increasing,
                          c.absolute(p));
                ok = false;
            }
            have_previous = true;
            previous_sample = sample_number;
        }

        if (seek_points.size() < options.max_seek_points) {
            seek_points.push_back(point);
        }
    }
    return ok;
}

// ---------------------------------------------------------------------------
// Frame header parsing
// ---------------------------------------------------------------------------

enum class FrameParseStatus {
    ok,
    truncated,
    bad_sync,
    bad_coded_number,
    bad_field_code,
    bad_reserved_bit,
    bad_crc8,
};

// Strict FLAC coded UTF-8: 1..7 bytes, no overlong encodings, no surrogates,
// value <= 2^36-1.
FrameParseStatus parse_coded_number(std::span<const std::byte> data,
                                    std::size_t pos,
                                    std::size_t& consumed,
                                    std::uint64_t& value) {
    if (pos >= data.size()) {
        return FrameParseStatus::truncated;
    }
    const std::uint8_t first = static_cast<std::uint8_t>(data[pos]);
    if (first < 0x80U) {
        consumed = 1;
        value = first;
        return FrameParseStatus::ok;
    }
    int extra = -1;
    std::uint8_t mask = 0U;
    if ((first & 0xE0U) == 0xC0U) {
        extra = 1;
        mask = 0x1FU;
    } else if ((first & 0xF0U) == 0xE0U) {
        extra = 2;
        mask = 0x0FU;
    } else if ((first & 0xF8U) == 0xF0U) {
        extra = 3;
        mask = 0x07U;
    } else if ((first & 0xFCU) == 0xF8U) {
        extra = 4;
        mask = 0x03U;
    } else if ((first & 0xFEU) == 0xFCU) {
        extra = 5;
        mask = 0x01U;
    } else if (first == 0xFEU) {
        extra = 6;
        mask = 0x01U;
    } else {
        return FrameParseStatus::bad_coded_number;
    }
    if (pos + 1 + static_cast<std::size_t>(extra) > data.size()) {
        return FrameParseStatus::truncated;
    }
    std::uint64_t decoded = first & mask;
    for (int i = 1; i <= extra; ++i) {
        const std::uint8_t byte = static_cast<std::uint8_t>(data[pos + i]);
        if ((byte & 0xC0U) != 0x80U) {
            return FrameParseStatus::bad_coded_number;
        }
        decoded = (decoded << 6) | (byte & 0x3FU);
    }
    // Reject overlong encodings and surrogate code points.
    if (extra == 1 && decoded < 0x80ULL) {
        return FrameParseStatus::bad_coded_number;
    }
    if (extra == 2 && decoded < 0x800ULL) {
        return FrameParseStatus::bad_coded_number;
    }
    if (extra >= 2 && decoded >= 0xD800ULL && decoded <= 0xDFFFULL) {
        return FrameParseStatus::bad_coded_number;
    }
    if (decoded > kMax36Bit) {
        return FrameParseStatus::bad_coded_number;
    }
    consumed = static_cast<std::size_t>(extra) + 1;
    value = decoded;
    return FrameParseStatus::ok;
}

FrameParseStatus parse_frame_header(std::span<const std::byte> data,
                                    std::size_t pos,
                                    FrameInfo& out,
                                    const StreamInfoFields* info) {
    if (data.size() - pos < 6) {
        return FrameParseStatus::truncated;
    }
    const std::uint8_t b0 = static_cast<std::uint8_t>(data[pos]);
    const std::uint8_t b1 = static_cast<std::uint8_t>(data[pos + 1]);
    if (b0 != 0xFFU || (b1 & 0xFCU) != 0xF8U) {
        return FrameParseStatus::bad_sync;
    }
    out.offset = pos;
    out.variable_block_size = (b1 & 0x02U) != 0;

    std::size_t number_len = 0;
    const FrameParseStatus number_status =
        parse_coded_number(data, pos + 2, number_len, out.coded_number);
    if (number_status != FrameParseStatus::ok) {
        return number_status;
    }

    const std::size_t p3 = pos + 2 + number_len;
    if (p3 + 1 >= data.size()) {
        return FrameParseStatus::truncated;
    }
    const std::uint8_t b3 = static_cast<std::uint8_t>(data[p3]);
    const std::uint8_t b4 = static_cast<std::uint8_t>(data[p3 + 1]);
    const std::uint8_t block_code = b3 >> 4;
    const std::uint8_t rate_code = b3 & 0x0FU;
    const std::uint8_t channel_code = (b4 >> 4) & 0x0FU;
    const std::uint8_t bps_code = (b4 >> 1) & 0x07U;
    if (block_code == 0 || channel_code > 0x0BU || bps_code == 0x03U ||
        bps_code > 0x06U || rate_code == 0x0FU) {
        return FrameParseStatus::bad_field_code;
    }

    std::size_t extra = 0;
    if (block_code == 6) {
        extra += 1;
    } else if (block_code == 7) {
        extra += 2;
    }
    if (rate_code == 12) {
        extra += 1;
    } else if (rate_code == 13 || rate_code == 14) {
        extra += 2;
    }
    const std::size_t crc_pos = p3 + 2 + extra;
    if (crc_pos >= data.size()) {
        return FrameParseStatus::truncated;
    }
    const std::size_t rate_extra_pos =
        p3 + 2 + (block_code == 6 ? 1U : block_code == 7 ? 2U : 0U);

    std::uint32_t block_size = 0;
    switch (block_code) {
    case 1: block_size = 192; break;
    case 2: block_size = 576; break;
    case 3: block_size = 1152; break;
    case 4: block_size = 2304; break;
    case 5: block_size = 4608; break;
    case 6:
        block_size = static_cast<std::uint32_t>(
                         static_cast<std::uint8_t>(data[p3 + 2])) +
                     1;
        break;
    case 7:
        block_size = (static_cast<std::uint32_t>(
                          static_cast<std::uint8_t>(data[p3 + 2]))
                      << 8) +
                     static_cast<std::uint32_t>(
                         static_cast<std::uint8_t>(data[p3 + 3])) +
                     1;
        break;
    default:
        block_size = 256U << (block_code - 8);
        break;
    }

    std::uint32_t sample_rate = 0;
    switch (rate_code) {
    case 0:
        if (info == nullptr || info->sample_rate == 0) {
            return FrameParseStatus::bad_field_code;
        }
        sample_rate = info->sample_rate;
        break;
    case 1: sample_rate = 88'200; break;
    case 2: sample_rate = 176'400; break;
    case 3: sample_rate = 192'000; break;
    case 4: sample_rate = 8'000; break;
    case 5: sample_rate = 16'000; break;
    case 6: sample_rate = 22'050; break;
    case 7: sample_rate = 24'000; break;
    case 8: sample_rate = 32'000; break;
    case 9: sample_rate = 44'100; break;
    case 10: sample_rate = 48'000; break;
    case 11: sample_rate = 96'000; break;
    case 12:
        sample_rate =
            static_cast<std::uint32_t>(
                static_cast<std::uint8_t>(data[rate_extra_pos])) *
            1000U;
        break;
    case 13:
        sample_rate =
            (static_cast<std::uint32_t>(
                 static_cast<std::uint8_t>(data[rate_extra_pos]))
             << 8) |
            static_cast<std::uint32_t>(
                static_cast<std::uint8_t>(data[rate_extra_pos + 1]));
        break;
    case 14:
        sample_rate =
            (static_cast<std::uint32_t>(
                 static_cast<std::uint8_t>(data[rate_extra_pos]))
             << 8) |
            static_cast<std::uint32_t>(
                static_cast<std::uint8_t>(data[rate_extra_pos + 1]));
        break;
    default:
        return FrameParseStatus::bad_field_code;
    }

    std::uint8_t channels = 0;
    if (channel_code <= 7U) {
        channels = static_cast<std::uint8_t>(channel_code + 1U);
    } else if (channel_code <= 10U) {
        channels = 2;
    } else {
        channels = 1;
    }
    static constexpr std::uint8_t kBpsTable[7] = {0, 8, 12, 0, 16, 20, 24};
    const std::uint8_t bits_per_sample =
        bps_code == 6 ? 32 : kBpsTable[bps_code];

    const std::uint8_t expected_crc =
        crc8(data.subspan(pos, crc_pos - pos));
    const std::uint8_t actual_crc =
        static_cast<std::uint8_t>(data[crc_pos]);
    if (expected_crc != actual_crc) {
        return FrameParseStatus::bad_crc8;
    }
    if ((b4 & 0x01U) != 0U) {
        return FrameParseStatus::bad_reserved_bit;
    }

    out.header_length = static_cast<std::uint32_t>(crc_pos - pos + 1);
    out.block_size = block_size;
    out.sample_rate = sample_rate;
    out.channels = channels;
    out.bits_per_sample = bits_per_sample;
    out.crc8 = actual_crc;
    return FrameParseStatus::ok;
}

} // namespace

[[nodiscard]] ErrorCode parse_status_error_public(
    FrameParseStatus status) noexcept {
    switch (status) {
    case FrameParseStatus::bad_sync:
        return ErrorCode::bad_frame_sync;
    case FrameParseStatus::bad_coded_number:
        return ErrorCode::bad_frame_coded_number;
    case FrameParseStatus::bad_field_code:
        return ErrorCode::bad_frame_field_code;
    case FrameParseStatus::bad_reserved_bit:
        return ErrorCode::bad_frame_reserved_bit;
    case FrameParseStatus::bad_crc8:
        return ErrorCode::bad_frame_crc8;
    case FrameParseStatus::truncated:
    case FrameParseStatus::ok:
        break;
    }
    return ErrorCode::truncated_stream;
}

ScanResult scan_frames(std::span<const std::byte> data,
                       std::uint64_t audio_start,
                       const StreamInfoFields& stream_info,
                       const Options& options,
                       const FrameVisitor& visitor) {
    ScanResult result;
    if (audio_start > data.size()) {
        add_error(result.errors, ErrorCode::truncated_stream, audio_start);
        return result;
    }

    std::size_t pos = static_cast<std::size_t>(audio_start);
    bool first_frame = true;
    bool resync = false;
    std::uint64_t previous_number = 0;

    while (pos < data.size()) {
        const std::uint8_t byte = static_cast<std::uint8_t>(data[pos]);
        if (byte != 0xFFU) {
            ++pos;
            continue;
        }
        if (pos + 1 >= data.size()) {
            add_error(result.errors, ErrorCode::truncated_stream, pos);
            break;
        }
        const std::uint8_t sync2 = static_cast<std::uint8_t>(data[pos + 1]);
        if ((sync2 & 0xFEU) != 0xF8U) {
            ++pos;
            continue;
        }

        FrameInfo frame;
        const FrameParseStatus status =
            parse_frame_header(data, pos, frame, &stream_info);
        if (status != FrameParseStatus::ok) {
            if (status == FrameParseStatus::truncated) {
                add_error(result.errors, ErrorCode::truncated_stream, pos);
                break;
            }
            // A candidate with a valid sync word but bad CRC, field code or
            // coded number is a malformed frame header, not payload: record
            // it before resuming the search.
            add_error(result.errors, parse_status_error_public(status), pos);
            ++pos;
            continue;
        }

        if (resync) {
            add_error(result.errors, ErrorCode::frame_sync_lost, frame.offset);
            resync = false;
        }

        if (options.verify_frame_sequence) {
            if (first_frame) {
                if (frame.coded_number != 0) {
                    add_error(result.errors,
                              ErrorCode::frame_number_out_of_sequence,
                              frame.offset);
                }
            } else if (frame.variable_block_size) {
                if (frame.coded_number <= previous_number) {
                    add_error(result.errors,
                              ErrorCode::frame_number_out_of_sequence,
                              frame.offset);
                }
            } else if (frame.coded_number != previous_number + 1) {
                add_error(result.errors,
                          ErrorCode::frame_number_out_of_sequence,
                          frame.offset);
            }
        }
        previous_number = frame.coded_number;
        first_frame = false;

        if (result.samples_seen >
            std::numeric_limits<std::uint64_t>::max() - frame.block_size) {
            add_error(result.errors, ErrorCode::sample_count_overflow,
                      frame.offset);
        } else {
            result.samples_seen += frame.block_size;
        }
        ++result.frames_seen;
        if (visitor) {
            visitor(frame);
        }
        const std::size_t next = pos + frame.header_length;
        pos = next;
        if (pos < data.size()) {
            const std::uint8_t nb =
                static_cast<std::uint8_t>(data[pos]);
            if (nb != 0xFFU || pos + 1 >= data.size() ||
                (static_cast<std::uint8_t>(data[pos + 1]) & 0xFEU) !=
                    0xF8U) {
                // Payload or garbage intervenes; require re-acquisition.
                resync = true;
            }
        }
    }

    if (first_frame) {
        add_error(result.errors, ErrorCode::no_audio_frames, audio_start);
    }
    if (resync) {
        add_error(result.errors, ErrorCode::frame_sync_lost,
                  static_cast<std::uint64_t>(pos));
    }
    if (options.verify_total_samples && stream_info.total_samples != 0 &&
        result.samples_seen != stream_info.total_samples) {
        add_error(result.errors, ErrorCode::total_samples_mismatch, audio_start);
    }
    result.valid = result.errors.empty();
    return result;
}

Report verify(std::span<const std::byte> data, const Options& options) {
    Report report;
    if (data.size() < 4) {
        add_error(report.errors, ErrorCode::truncated_stream, data.size());
        return report;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        if (data[i] != kFlacMarker[i]) {
            add_error(report.errors, ErrorCode::bad_marker, 0);
            return report;
        }
    }

    std::size_t pos = 4;
    bool chain_ended = false;
    bool streaminfo_seen = false;
    bool seektable_seen = false;
    bool vorbis_seen = false;
    bool cuesheet_seen = false;

    while (!chain_ended) {
        if (!Cursor(data).fits(pos, 4)) {
            add_error(report.errors, ErrorCode::no_last_metadata_flag, pos);
            return report;
        }
        const Cursor cursor(data);
        const std::uint8_t flags = cursor.u8(pos);
        const bool last = (flags & 0x80U) != 0;
        const std::uint8_t type_raw = static_cast<std::uint8_t>(flags & 0x7FU);
        const std::uint32_t length = cursor.u24be(pos + 1);
        const std::uint64_t block_offset = cursor.absolute(pos);

        if (!cursor.fits(pos + 4, length)) {
            add_error(report.errors, ErrorCode::block_length_out_of_bounds,
                      block_offset + 1);
            return report;
        }

        const std::span<const std::byte> body =
            data.subspan(pos + 4, length);

        if (report.blocks.size() >= options.max_blocks) {
            add_error(report.errors, ErrorCode::record_limit_exceeded,
                      block_offset);
            return report;
        }
        report.blocks.push_back(
            BlockInfo{type_raw, block_offset, length, last});

        if (type_raw == static_cast<std::uint8_t>(BlockType::invalid)) {
            add_error(report.errors, ErrorCode::invalid_block_type, block_offset);
            return report;
        }
        if (type_raw > static_cast<std::uint8_t>(BlockType::picture) &&
            type_raw < static_cast<std::uint8_t>(BlockType::invalid)) {
            if (options.reject_reserved_block_types) {
                add_error(report.errors, ErrorCode::reserved_block_type,
                          block_offset);
                return report;
            }
        }

        if (!streaminfo_seen) {
            if (type_raw !=
                static_cast<std::uint8_t>(BlockType::streaminfo)) {
                add_error(report.errors, ErrorCode::streaminfo_not_first,
                          block_offset);
                return report;
            }
        } else if (type_raw ==
                   static_cast<std::uint8_t>(BlockType::streaminfo)) {
            add_error(report.errors, ErrorCode::multiple_streaminfo,
                      block_offset);
            return report;
        }

        switch (static_cast<BlockType>(type_raw)) {
        case BlockType::streaminfo:
            if (validate_streaminfo(body, block_offset + 4,
                                    report.stream_info, report.errors)) {
                streaminfo_seen = true;
                report.has_stream_info = true;
            }
            break;
        case BlockType::application:
            validate_application(body, block_offset + 4, report.errors);
            break;
        case BlockType::seektable:
            if (seektable_seen) {
                add_error(report.errors,
                          ErrorCode::multiple_singleton_block, block_offset);
            }
            seektable_seen = true;
            validate_seektable(body, block_offset + 4, options,
                               report.seek_points, report.errors);
            break;
        case BlockType::vorbis_comment:
            if (vorbis_seen) {
                add_error(report.errors,
                          ErrorCode::multiple_singleton_block, block_offset);
            }
            vorbis_seen = true;
            validate_vorbis_comment(body, block_offset + 4, report.errors);
            break;
        case BlockType::cuesheet:
            if (cuesheet_seen) {
                add_error(report.errors,
                          ErrorCode::multiple_singleton_block, block_offset);
            }
            cuesheet_seen = true;
            validate_cuesheet(body, block_offset + 4, report.errors);
            break;
        case BlockType::picture:
            validate_picture(body, block_offset + 4, report.errors);
            break;
        case BlockType::padding:
            break;
        default:
            break;
        }

        pos += 4 + length;
        if (pos > data.size()) {
            add_error(report.errors, ErrorCode::block_length_out_of_bounds,
                      block_offset + 1);
            return report;
        }
        if (last) {
            chain_ended = true;
        }
    }

    if (!streaminfo_seen) {
        add_error(report.errors, ErrorCode::streaminfo_not_first, 4);
        return report;
    }

    report.audio_start_offset = pos;
    for (const SeekPointInfo& point : report.seek_points) {
        if (point.placeholder) {
            continue;
        }
        if (point.frame_offset < report.audio_start_offset ||
            point.frame_offset >= data.size()) {
            add_error(report.errors,
                      ErrorCode::seekpoint_offset_out_of_bounds,
                      point.frame_offset);
        } else if (options.verify_seekpoint_sync) {
            const std::size_t off =
                static_cast<std::size_t>(point.frame_offset);
            if (off + 1 >= data.size() ||
                static_cast<std::uint8_t>(data[off]) != 0xFFU ||
                (static_cast<std::uint8_t>(data[off + 1]) & 0xFEU) != 0xF8U) {
                add_error(report.errors, ErrorCode::seekpoint_not_a_frame,
                          point.frame_offset);
            }
        }
    }

    const ScanResult scan = scan_frames(
        data, report.audio_start_offset, report.stream_info, options,
        [&](const FrameInfo& frame) {
            if (report.frames.size() < options.max_frames) {
                report.frames.push_back(frame);
            }
        });
    if (!scan.errors.empty()) {
        report.errors.insert(report.errors.end(), scan.errors.begin(),
                             scan.errors.end());
    }
    if (!report.frames.empty()) {
        report.first_frame_offset = report.frames.front().offset;
    }
    if (scan.frames_seen > options.max_frames) {
        add_error(report.errors, ErrorCode::record_limit_exceeded,
                  report.audio_start_offset);
    }
    report.valid = report.errors.empty();
    return report;
}

Report verify(std::span<const std::uint8_t> data, const Options& options) {
    const std::span<const std::byte> bytes{
        reinterpret_cast<const std::byte*>(data.data()), data.size()};
    return verify(bytes, options);
}

const char* error_message(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::ok:
        return "ok";
    case ErrorCode::truncated_stream:
        return "stream ends before a declared structure is complete";
    case ErrorCode::bad_marker:
        return "missing fLaC marker";
    case ErrorCode::invalid_block_type:
        return "metadata block type 127 is invalid";
    case ErrorCode::reserved_block_type:
        return "reserved metadata block type encountered";
    case ErrorCode::streaminfo_not_first:
        return "STREAMINFO must be the first metadata block";
    case ErrorCode::multiple_streaminfo:
        return "duplicate STREAMINFO metadata block";
    case ErrorCode::multiple_singleton_block:
        return "duplicate singleton metadata block";
    case ErrorCode::no_last_metadata_flag:
        return "metadata chain never sets the last-metadata-block flag";
    case ErrorCode::block_length_out_of_bounds:
        return "metadata block length extends past end of stream";
    case ErrorCode::bad_streaminfo:
        return "malformed STREAMINFO fields";
    case ErrorCode::bad_seektable_length:
        return "SEEKTABLE length is not a positive multiple of 18";
    case ErrorCode::bad_seekpoint_placeholder:
        return "inconsistent SEEKTABLE placeholder entry";
    case ErrorCode::seekpoint_sample_not_increasing:
        return "SEEKTABLE sample numbers are not strictly increasing";
    case ErrorCode::seekpoint_offset_out_of_bounds:
        return "SEEKTABLE frame offset points outside the audio region";
    case ErrorCode::seekpoint_not_a_frame:
        return "SEEKTABLE offset does not land on a frame sync";
    case ErrorCode::bad_application_block:
        return "APPLICATION block shorter than its 4-byte registered id";
    case ErrorCode::bad_vorbis_comment:
        return "malformed VORBIS_COMMENT block";
    case ErrorCode::bad_cuesheet:
        return "malformed CUESHEET block";
    case ErrorCode::bad_picture:
        return "malformed PICTURE block";
    case ErrorCode::no_audio_frames:
        return "stream contains no parseable audio frames";
    case ErrorCode::frame_sync_lost:
        return "frame sync lost and had to be re-acquired";
    case ErrorCode::bad_frame_sync:
        return "frame sync code or fixed bits are wrong";
    case ErrorCode::bad_frame_coded_number:
        return "malformed coded UTF-8 frame/sample number";
    case ErrorCode::bad_frame_field_code:
        return "invalid frame header field code";
    case ErrorCode::bad_frame_reserved_bit:
        return "frame header reserved bit is not zero";
    case ErrorCode::bad_frame_crc8:
        return "frame header CRC-8 mismatch";
    case ErrorCode::frame_number_out_of_sequence:
        return "frame/sample number is not in strict sequence";
    case ErrorCode::sample_count_overflow:
        return "accumulated sample count overflows 64 bits";
    case ErrorCode::total_samples_mismatch:
        return "decoded sample count does not match STREAMINFO total samples";
    case ErrorCode::record_limit_exceeded:
        return "configured record cap exceeded";
    }
    return "unknown error";
}

} // namespace flac_verify
