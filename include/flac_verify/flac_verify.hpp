#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace flac_verify {

// FLAC metadata block type numbers (FLAC format specification, section 8).
enum class BlockType : std::uint8_t {
    streaminfo = 0,
    padding = 1,
    application = 2,
    seektable = 3,
    vorbis_comment = 4,
    cuesheet = 5,
    picture = 6,
    invalid = 127,
};

enum class ErrorCode : std::uint8_t {
    ok = 0,
    truncated_stream,
    bad_marker,
    invalid_block_type,
    reserved_block_type,
    streaminfo_not_first,
    multiple_streaminfo,
    multiple_singleton_block,
    no_last_metadata_flag,
    block_length_out_of_bounds,
    bad_streaminfo,
    bad_seektable_length,
    bad_seekpoint_placeholder,
    seekpoint_sample_not_increasing,
    seekpoint_offset_out_of_bounds,
    seekpoint_not_a_frame,
    bad_application_block,
    bad_vorbis_comment,
    bad_cuesheet,
    bad_picture,
    no_audio_frames,
    frame_sync_lost,
    bad_frame_sync,
    bad_frame_coded_number,
    bad_frame_field_code,
    bad_frame_reserved_bit,
    bad_frame_crc8,
    frame_number_out_of_sequence,
    sample_count_overflow,
    total_samples_mismatch,
    record_limit_exceeded,
};

struct Error {
    ErrorCode code = ErrorCode::ok;
    std::uint64_t offset = 0;
};

struct BlockInfo {
    std::uint8_t type_raw = 0;
    std::uint64_t offset = 0;       // Offset of the 4-byte block header.
    std::uint32_t length = 0;       // Declared block data length.
    bool last_metadata = false;
};

struct SeekPointInfo {
    std::uint64_t sample_number = 0;
    std::uint64_t frame_offset = 0; // Absolute byte offset within the whole FLAC stream.
    std::uint16_t frame_samples = 0;
    bool placeholder = false;
};

struct FrameInfo {
    std::uint64_t offset = 0;       // Offset of the 0xFF sync byte.
    std::uint32_t header_length = 0;
    std::uint32_t block_size = 0;   // Inter-channel samples carried by the frame.
    std::uint32_t sample_rate = 0;
    std::uint8_t channels = 0;
    std::uint8_t bits_per_sample = 0;
    std::uint8_t crc8 = 0;
    std::uint64_t coded_number = 0; // Frame number (fixed block size) or sample number (variable).
    bool variable_block_size = false;
};

struct StreamInfoFields {
    std::uint16_t min_block_size = 0;
    std::uint16_t max_block_size = 0;
    std::uint32_t min_frame_size = 0;
    std::uint32_t max_frame_size = 0;
    std::uint32_t sample_rate = 0;
    std::uint8_t channels_minus_one = 0;
    std::uint8_t bits_per_sample_minus_one = 0;
    std::uint64_t total_samples = 0;
};

struct Options {
    // Reject block type numbers 7..126 (reserved) instead of just warning.
    bool reject_reserved_block_types = false;
    // Verify that every non-placeholder seek offset lands on a frame sync (0xFFF8/0xFFF9).
    bool verify_seekpoint_sync = true;
    // Enforce strict frame/sample number ordering (0,1,2,... / strictly increasing).
    bool verify_frame_sequence = true;
    // Cross-check total decoded samples against STREAMINFO total samples.
    bool verify_total_samples = true;
    // Hard caps keeping worst-case working memory below 16 MiB.
    std::size_t max_blocks = 150'000;
    std::size_t max_frames = 150'000;
    std::size_t max_seek_points = 150'000;
};

struct Report {
    bool valid = false;
    std::vector<Error> errors;
    std::vector<BlockInfo> blocks;
    std::vector<SeekPointInfo> seek_points;
    std::vector<FrameInfo> frames;
    std::uint64_t audio_start_offset = 0;
    std::uint64_t first_frame_offset = 0;
    StreamInfoFields stream_info{};
    bool has_stream_info = false;

    [[nodiscard]] const Error* first_error() const noexcept {
        return errors.empty() ? nullptr : &errors.front();
    }
};

// Full verification pass over a complete, externally owned FLAC byte stream.
// The input is never modified and never copied; the function itself allocates
// only the vectors inside the returned report.
[[nodiscard]] Report verify(std::span<const std::byte> data, const Options& options = {});

// Convenience overload for byte buffers represented as unsigned char / uint8_t.
[[nodiscard]] Report verify(std::span<const std::uint8_t> data, const Options& options = {});

// Streaming-style frame walk. Invokes `visitor` for every valid frame header
// found in [audio_start, data.size()). On desync, the header checksum and the
// strict UTF-8 coded number are used to distinguish real frames from payload
// look-alikes; all parse failures are reported instead of causing out-of-bounds
// reads.
using FrameVisitor = std::function<void(const FrameInfo&)>;

struct ScanResult {
    bool valid = false;
    std::vector<Error> errors;
    std::uint64_t frames_seen = 0;
    std::uint64_t samples_seen = 0;
};

[[nodiscard]] ScanResult scan_frames(std::span<const std::byte> data,
                                     std::uint64_t audio_start,
                                     const StreamInfoFields& stream_info,
                                     const Options& options = {},
                                     const FrameVisitor& visitor = {});

[[nodiscard]] const char* error_message(ErrorCode code) noexcept;

} // namespace flac_verify
