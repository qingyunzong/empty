#pragma once

#include <cstddef>
#include <cstdint>

namespace webpguard {

enum class ParseError : std::uint8_t {
    kOk = 0,
    // Container envelope errors.
    kTruncatedRiffHeader,
    kInvalidRiffSignature,
    kInvalidRiffFormType,
    kRiffSizeExceedsBuffer,
    kRiffDeclaredTruncated,
    kChunkHeaderOutOfBounds,
    kChunkBodyOutOfBounds,
    kMissingChunkPadding,
    kCursorOverflow,
    // Duplicate / mutually exclusive / ordering errors.
    kDuplicateVp8,
    kDuplicateVp8l,
    kDuplicateVp8x,
    kDuplicateAlph,
    kDuplicateAnim,
    kDuplicateAnmf,
    kVp8AndVp8lBothPresent,
    kVp8xNotFirst,
    kAnimBeforeVp8x,
    kAnimAfterFrames,
    kAnmfWithoutAnim,
    kAlphWithoutVp8x,
    kIccpWithoutVp8x,
    kBitstreamAfterFrames,
    kFramesAndTopLevelBitstream,
    kDuplicateOptionalChunk,
    kUnknownChunkRejected,
    // Fixed-size / reserved bit / body content errors.
    kInvalidVp8xSize,
    kVp8xReservedBitsSet,
    kInvalidVp8Body,
    kInvalidVp8lBody,
    kInvalidAlphSize,
    kAlphReservedBitsSet,
    kInvalidAnimSize,
    kInvalidAnmfSize,
    kAnmfReservedBitsSet,
    kAnmfMissingBitstream,
    // Geometry / arithmetic overflow errors.
    kCanvasDimensionZero,
    kCanvasProductOverflow,
    kCanvasPixelLimitExceeded,
    kFrameGeometryOutOfBounds,
    kCanvasDimensionMismatch,
    kFrameDimensionMismatch,
    kFrameLimitExceeded,
    // Terminal state errors.
    kNoBitstreamChunk,
    kEmptyInput
};

enum class MetadataWarning : std::uint8_t {
    kTrailingBytesAfterContainer = 0,
    kVp8StartCodeMismatch,
    kVp8lSignatureMismatch,
    kAlphFlagInconsistent,
    kAnimationFlagNotSet,
    kXmpFlagNotSet,
    kExifFlagNotSet,
    kIccpFlagNotSet
};

struct Vp8xFlags {
    bool has_alpha;
    bool has_animation;
    bool has_xmp;
    bool has_exif;
    bool has_icc_profile;
    std::uint8_t raw;
};

struct FrameMetadata {
    std::uint32_t x;
    std::uint32_t y;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t duration;
    bool blend;
    bool dispose;
    bool uses_lossless;
    bool has_alpha_chunk;
};

struct Metadata {
    bool is_vp8x = false;
    bool is_animated = false;
    bool has_alpha = false;
    bool has_lossy_bitstream = false;
    bool has_lossless_bitstream = false;

    Vp8xFlags vp8x_flags{};

    std::uint32_t canvas_width = 0;
    std::uint32_t canvas_height = 0;

    std::uint32_t background_color = 0;
    std::uint16_t loop_count = 0;

    std::uint32_t frame_count = 0;
    std::uint32_t chunk_count = 0;

    bool has_icc_profile = false;
    bool has_xmp = false;
    bool has_exif = false;

    std::uint64_t warnings = 0;

    bool has_warning(MetadataWarning warning) const noexcept {
        return (warnings & (std::uint64_t{1} << static_cast<unsigned>(warning))) != 0;
    }
};

struct ParseOptions {
    // Reject input bytes that extend beyond the declared RIFF container.
    bool reject_trailing_bytes = true;
    // Reject RIFF containers whose declared size extends beyond the input buffer.
    bool reject_declared_truncation = true;
    // Reject non-zero reserved bits in VP8X, ALPH and ANMF headers.
    bool reject_reserved_bits = true;
    // Reject ALPH chunks when no VP8X container is present.
    bool require_vp8x_for_alph = true;
    // Reject ICCP chunks when the VP8X ICCP flag is clear / VP8X absent.
    bool require_vp8x_for_iccp = true;
    // Reject any chunk whose FourCC is not defined by the WebP spec.
    bool reject_unknown_chunks = true;
    // Reject bitstream dimensions that disagree with VP8X/ANMF geometry.
    bool enforce_dimension_consistency = true;
    // Maximum number of ANMF frames accepted in one scan. 0 disables the cap.
    std::uint32_t max_frames = 1u << 20;
    // Maximum accepted canvas pixel count (width * height). 0 disables the cap.
    std::uint64_t max_canvas_pixels = 0x100000000ULL;
};

struct ParseResult {
    ParseError error = ParseError::kOk;
    std::size_t error_offset = 0;
    Metadata metadata{};

    explicit operator bool() const noexcept { return error == ParseError::kOk; }
};

// Parses and validates a WebP RIFF container held entirely in caller-owned memory.
// The buffer is never modified or copied; the routine performs no heap allocations.
[[nodiscard]] ParseResult parse_webp(const std::uint8_t* data, std::size_t size,
                                     const ParseOptions& options = {}) noexcept;

const char* parse_error_name(ParseError error) noexcept;

}  // namespace webpguard
