#include "webpguard/webp_guard.hpp"

namespace webpguard {
namespace {

constexpr std::uint32_t kRiff = 0x46464952u;  // "RIFF"
constexpr std::uint32_t kWebp = 0x50424557u;  // "WEBP"
constexpr std::uint32_t kVp8  = 0x20385056u;  // "VP8 "
constexpr std::uint32_t kVp8l = 0x4c385056u;  // "VP8L"
constexpr std::uint32_t kVp8x = 0x58385056u;  // "VP8X"
constexpr std::uint32_t kAlph = 0x48504c41u;  // "ALPH"
constexpr std::uint32_t kAnim = 0x4d494e41u;  // "ANIM"
constexpr std::uint32_t kAnmf = 0x464d4e41u;  // "ANMF"
constexpr std::uint32_t kIccp = 0x50434349u;  // "ICCP"
constexpr std::uint32_t kExif = 0x46495845u;  // "EXIF"
constexpr std::uint32_t kXmp  = 0x20504d58u;  // "XMP "

class Reader {
public:
    Reader(const std::uint8_t* data, std::size_t size) noexcept
        : data_(data), end_(size), pos_(0) {}

    std::size_t position() const noexcept { return pos_; }
    std::size_t remaining() const noexcept { return end_ - pos_; }
    bool eof() const noexcept { return pos_ == end_; }

    bool skip(std::size_t count) noexcept {
        if (count > end_ - pos_) {
            pos_ = end_;
            return false;
        }
        pos_ += count;
        return true;
    }

    bool read_bytes(std::size_t count, const std::uint8_t*& out) noexcept {
        if (count > end_ - pos_) {
            pos_ = end_;
            return false;
        }
        out = data_ + pos_;
        pos_ += count;
        return true;
    }

    bool u8(std::uint8_t& out) noexcept {
        const std::uint8_t* p = nullptr;
        if (!read_bytes(1, p)) return false;
        out = *p;
        return true;
    }

    bool u16(std::uint16_t& out) noexcept {
        const std::uint8_t* p = nullptr;
        if (!read_bytes(2, p)) return false;
        out = static_cast<std::uint16_t>(static_cast<unsigned>(p[0]) |
                                         (static_cast<unsigned>(p[1]) << 8));
        return true;
    }

    bool u24(std::uint32_t& out) noexcept {
        const std::uint8_t* p = nullptr;
        if (!read_bytes(3, p)) return false;
        out = static_cast<std::uint32_t>(p[0]) |
              (static_cast<std::uint32_t>(p[1]) << 8) |
              (static_cast<std::uint32_t>(p[2]) << 16);
        return true;
    }

    bool u32(std::uint32_t& out) noexcept {
        const std::uint8_t* p = nullptr;
        if (!read_bytes(4, p)) return false;
        out = static_cast<std::uint32_t>(p[0]) |
              (static_cast<std::uint32_t>(p[1]) << 8) |
              (static_cast<std::uint32_t>(p[2]) << 16) |
              (static_cast<std::uint32_t>(p[3]) << 24);
        return true;
    }

    Reader sub_reader(std::size_t length) noexcept {
        std::size_t available = end_ - pos_;
        std::size_t take = length < available ? length : available;
        Reader child(data_ + pos_, take);
        pos_ += take;
        return child;
    }

private:
    const std::uint8_t* data_;
    std::size_t end_;
    std::size_t pos_;
};

bool frame_geometry_overflow(std::uint32_t x, std::uint32_t y, std::uint32_t width,
                             std::uint32_t height, std::uint32_t canvas_width,
                             std::uint32_t canvas_height) noexcept {
    if (width == 0 || height == 0) return true;
    std::uint64_t right = 0;
    std::uint64_t bottom = 0;
    if (__builtin_add_overflow(static_cast<std::uint64_t>(x),
                               static_cast<std::uint64_t>(width), &right) ||
        __builtin_add_overflow(static_cast<std::uint64_t>(y),
                               static_cast<std::uint64_t>(height), &bottom)) {
        return true;
    }
    return right > canvas_width || bottom > canvas_height;
}

void warn(Metadata& metadata, MetadataWarning warning) noexcept {
    metadata.warnings |= std::uint64_t{1} << static_cast<unsigned>(warning);
}

ParseResult fail(ParseError error, std::size_t offset) noexcept {
    ParseResult result;
    result.error = error;
    result.error_offset = offset;
    return result;
}

bool read_lossy_dimensions(Reader& body, std::uint32_t& width, std::uint32_t& height,
                           Metadata& metadata) noexcept {
    if (body.remaining() < 11) return false;
    std::uint16_t start0 = 0;
    std::uint16_t start1 = 0;
    std::uint16_t start2 = 0;
    if (!body.u16(start0) || !body.u16(start1) || !body.u16(start2)) return false;
    if (start0 != 0x9d01u || start1 != 0x2au || start2 != 0x01u) {
        warn(metadata, MetadataWarning::kVp8StartCodeMismatch);
    }
    if (!body.skip(1)) return false;
    const std::uint8_t* dims = nullptr;
    if (!body.read_bytes(4, dims)) return false;
    width = static_cast<std::uint32_t>(dims[0]) |
            (static_cast<std::uint32_t>(dims[1] & 0x3fu) << 8);
    height = static_cast<std::uint32_t>(dims[2]) |
             (static_cast<std::uint32_t>(dims[3] & 0x3fu) << 8);
    return width != 0 && height != 0;
}

bool read_lossless_dimensions(Reader& body, std::uint32_t& width, std::uint32_t& height,
                              Metadata& metadata) noexcept {
    if (body.remaining() < 8) return false;
    std::uint8_t signature = 0;
    std::uint32_t packed = 0;
    std::uint32_t dimension_bits = 0;
    if (!body.u8(signature) || !body.u24(packed) || !body.u32(dimension_bits)) {
        return false;
    }
    if (signature != 0x2fu || packed != 0x4c5056u) {
        warn(metadata, MetadataWarning::kVp8lSignatureMismatch);
    }
    width = (dimension_bits & 0x3fffu) + 1u;
    height = ((dimension_bits >> 14) & 0x3fffu) + 1u;
    return true;
}

bool read_bitstream(Reader sub_body, bool lossless, FrameMetadata& frame,
                    Metadata& metadata) noexcept {
    if (lossless) {
        frame.uses_lossless = true;
        metadata.has_lossless_bitstream = true;
        return read_lossless_dimensions(sub_body, frame.width, frame.height, metadata);
    }
    metadata.has_lossy_bitstream = true;
    return read_lossy_dimensions(sub_body, frame.width, frame.height, metadata);
}

ParseResult parse_anmf(Reader& outer, std::uint32_t body_size, std::size_t chunk_start,
                       const ParseOptions& options, Metadata& metadata) noexcept {
    Reader body = outer.sub_reader(body_size);
    if (body.remaining() < 16) {
        return fail(ParseError::kInvalidAnmfSize, chunk_start);
    }

    FrameMetadata frame{};
    std::uint32_t frame_x = 0;
    std::uint32_t frame_y = 0;
    std::uint32_t frame_width_minus_one = 0;
    std::uint32_t frame_height_minus_one = 0;
    body.u24(frame_x);
    body.u24(frame_y);
    body.u24(frame_width_minus_one);
    body.u24(frame_height_minus_one);
    body.u32(frame.duration);
    std::uint8_t frame_flags = 0;
    body.u8(frame_flags);
    if (options.reject_reserved_bits && (frame_flags & 0xfcu) != 0) {
        return fail(ParseError::kAnmfReservedBitsSet, chunk_start + 12);
    }
    frame.x = frame_x;
    frame.y = frame_y;
    frame.width = frame_width_minus_one + 1u;
    frame.height = frame_height_minus_one + 1u;
    std::uint32_t declared_width = frame.width;
    std::uint32_t declared_height = frame.height;
    frame.blend = (frame_flags & 0x02u) == 0;
    frame.dispose = (frame_flags & 0x01u) != 0;

    if (metadata.is_vp8x &&
        frame_geometry_overflow(frame.x, frame.y, frame.width, frame.height,
                                metadata.canvas_width, metadata.canvas_height)) {
        return fail(ParseError::kFrameGeometryOutOfBounds, chunk_start);
    }

    bool saw_alph = false;
    bool saw_bitstream = false;
    std::uint32_t bitstream_width = 0;
    std::uint32_t bitstream_height = 0;

    while (!body.eof()) {
        std::size_t sub_start = body.position();
        std::uint32_t fourcc = 0;
        std::uint32_t sub_size = 0;
        if (!body.u32(fourcc) || !body.u32(sub_size)) {
            return fail(ParseError::kChunkHeaderOutOfBounds, chunk_start + sub_start);
        }
        if (sub_size > body.remaining()) {
            return fail(ParseError::kChunkBodyOutOfBounds, chunk_start + sub_start);
        }
        std::size_t sub_body_start = body.position();
        Reader sub_body = body.sub_reader(sub_size);

        if (fourcc == kAlph) {
            if (saw_alph) {
                return fail(ParseError::kDuplicateAlph, chunk_start + sub_start);
            }
            if (sub_body.remaining() < 1) {
                return fail(ParseError::kInvalidAlphSize, chunk_start + sub_start);
            }
            std::uint8_t alph_flags = 0;
            sub_body.u8(alph_flags);
            if (options.reject_reserved_bits && (alph_flags & 0xf0u) != 0) {
                return fail(ParseError::kAlphReservedBitsSet, chunk_start + sub_start);
            }
            saw_alph = true;
            frame.has_alpha_chunk = true;
        } else if (fourcc == kVp8 || fourcc == kVp8l) {
            if (saw_bitstream) {
                return fail(fourcc == kVp8 ? ParseError::kDuplicateVp8
                                           : ParseError::kDuplicateVp8l,
                            chunk_start + sub_start);
            }
            bool lossless = fourcc == kVp8l;
            if (!read_bitstream(sub_body, lossless, frame, metadata)) {
                return fail(lossless ? ParseError::kInvalidVp8lBody
                                     : ParseError::kInvalidVp8Body,
                            chunk_start + sub_start);
            }
            saw_bitstream = true;
            bitstream_width = frame.width;
            bitstream_height = frame.height;
        } else {
            return fail(ParseError::kUnknownChunkRejected, chunk_start + sub_start);
        }

        if ((sub_size & 1u) != 0) {
            if (body.remaining() < 1) {
                return fail(ParseError::kMissingChunkPadding,
                            chunk_start + sub_body_start + sub_size);
            }
            std::uint8_t padding = 0;
            body.u8(padding);
        }
    }

    if (!saw_bitstream) {
        return fail(ParseError::kAnmfMissingBitstream, chunk_start);
    }
    if (options.enforce_dimension_consistency &&
        (bitstream_width != declared_width ||
         bitstream_height != declared_height)) {
        return fail(ParseError::kFrameDimensionMismatch, chunk_start);
    }
    metadata.frame_count++;
    return fail(ParseError::kOk, 0);
}

}  // namespace

ParseResult parse_webp(const std::uint8_t* data, std::size_t size,
                       const ParseOptions& options) noexcept {
    if (data == nullptr || size == 0) {
        return fail(ParseError::kEmptyInput, 0);
    }

    Reader reader(data, size);
    Metadata metadata;

    std::uint32_t riff_magic = 0;
    std::uint32_t riff_size = 0;
    std::uint32_t form_type = 0;
    if (!reader.u32(riff_magic)) {
        return fail(ParseError::kTruncatedRiffHeader, reader.position());
    }
    if (riff_magic != kRiff) {
        return fail(ParseError::kInvalidRiffSignature, 0);
    }
    if (!reader.u32(riff_size)) {
        return fail(ParseError::kTruncatedRiffHeader, reader.position());
    }
    if (!reader.u32(form_type)) {
        return fail(ParseError::kTruncatedRiffHeader, reader.position());
    }
    if (form_type != kWebp) {
        return fail(ParseError::kInvalidRiffFormType, 8);
    }

    std::uint64_t declared_end = static_cast<std::uint64_t>(riff_size) + 8u;
    if (declared_end > size) {
        if (options.reject_declared_truncation) {
            return fail(ParseError::kRiffDeclaredTruncated, 4);
        }
    } else if (declared_end < size) {
        if (options.reject_trailing_bytes) {
            return fail(ParseError::kRiffSizeExceedsBuffer,
                        static_cast<std::size_t>(declared_end));
        }
        warn(metadata, MetadataWarning::kTrailingBytesAfterContainer);
    }

    std::size_t container_end =
        declared_end < size ? static_cast<std::size_t>(declared_end) : size;

    bool saw_vp8 = false;
    bool saw_vp8l = false;
    bool saw_vp8x = false;
    bool saw_alph = false;
    bool saw_anim = false;
    bool saw_anmf = false;
    bool saw_iccp = false;
    bool saw_exif = false;
    bool saw_xmp = false;
    while (reader.position() < container_end) {
        std::size_t chunk_start = reader.position();
        std::uint32_t fourcc = 0;
        std::uint32_t chunk_size = 0;
        if (!reader.u32(fourcc) || !reader.u32(chunk_size)) {
            return fail(ParseError::kChunkHeaderOutOfBounds, chunk_start);
        }
        if (chunk_size > reader.remaining()) {
            return fail(ParseError::kChunkBodyOutOfBounds, chunk_start);
        }
        std::size_t body_start = reader.position();
        Reader body(nullptr, 0);
        if (fourcc != kAnmf) {
            body = reader.sub_reader(chunk_size);
        }
        metadata.chunk_count++;

        if (fourcc == kVp8x) {
            if (saw_vp8x) {
                return fail(ParseError::kDuplicateVp8x, chunk_start);
            }
            if (metadata.chunk_count != 1) {
                return fail(ParseError::kVp8xNotFirst, chunk_start);
            }
            if (chunk_size != 10) {
                return fail(ParseError::kInvalidVp8xSize, chunk_start);
            }
            std::uint8_t flags = 0;
            std::uint32_t canvas_minus_one_width = 0;
            std::uint32_t canvas_minus_one_height = 0;
            body.u8(flags);
            std::uint32_t reserved = 0;
            body.u24(reserved);
            body.u24(canvas_minus_one_width);
            body.u24(canvas_minus_one_height);
            if (options.reject_reserved_bits && reserved != 0) {
                return fail(ParseError::kVp8xReservedBitsSet, chunk_start);
            }
            if (options.reject_reserved_bits && (flags & 0xe0u) != 0) {
                return fail(ParseError::kVp8xReservedBitsSet, chunk_start);
            }
            std::uint32_t canvas_width = canvas_minus_one_width + 1u;
            std::uint32_t canvas_height = canvas_minus_one_height + 1u;
            if (canvas_width == 0 || canvas_height == 0) {
                return fail(ParseError::kCanvasDimensionZero, chunk_start);
            }
            std::uint64_t pixels =
                static_cast<std::uint64_t>(canvas_width) *
                static_cast<std::uint64_t>(canvas_height);
            if (options.max_canvas_pixels != 0 &&
                pixels > options.max_canvas_pixels) {
                return fail(ParseError::kCanvasPixelLimitExceeded, chunk_start);
            }
            metadata.is_vp8x = true;
            metadata.canvas_width = canvas_width;
            metadata.canvas_height = canvas_height;
            metadata.vp8x_flags.raw = flags;
            metadata.vp8x_flags.has_icc_profile = (flags & 0x20u) != 0;
            metadata.vp8x_flags.has_alpha = (flags & 0x10u) != 0;
            metadata.vp8x_flags.has_exif = (flags & 0x08u) != 0;
            metadata.vp8x_flags.has_xmp = (flags & 0x04u) != 0;
            metadata.vp8x_flags.has_animation = (flags & 0x02u) != 0;
            metadata.has_alpha = metadata.vp8x_flags.has_alpha;
            metadata.is_animated = metadata.vp8x_flags.has_animation;
            saw_vp8x = true;
        } else if (fourcc == kVp8 || fourcc == kVp8l) {
            if (saw_anmf) {
                return fail(ParseError::kBitstreamAfterFrames, chunk_start);
            }
            if (fourcc == kVp8) {
                if (saw_vp8) return fail(ParseError::kDuplicateVp8, chunk_start);
            } else if (saw_vp8l) {
                return fail(ParseError::kDuplicateVp8l, chunk_start);
            }
            if (saw_vp8 || saw_vp8l) {
                return fail(ParseError::kVp8AndVp8lBothPresent, chunk_start);
            }
            FrameMetadata frame{};
            bool lossless = fourcc == kVp8l;
            if (!read_bitstream(body, lossless, frame, metadata)) {
                return fail(lossless ? ParseError::kInvalidVp8lBody
                                     : ParseError::kInvalidVp8Body,
                            chunk_start);
            }
            if (fourcc == kVp8) {
                saw_vp8 = true;
            } else {
                saw_vp8l = true;
            }
            if (!metadata.is_vp8x) {
                metadata.canvas_width = frame.width;
                metadata.canvas_height = frame.height;
            } else if (options.enforce_dimension_consistency &&
                       (frame.width != metadata.canvas_width ||
                        frame.height != metadata.canvas_height)) {
                return fail(ParseError::kCanvasDimensionMismatch, chunk_start);
            }
        } else {
            if (fourcc == kAlph) {
                if (saw_alph) {
                    return fail(ParseError::kDuplicateAlph, chunk_start);
                }
                if (options.require_vp8x_for_alph && !saw_vp8x) {
                    return fail(ParseError::kAlphWithoutVp8x, chunk_start);
                }
                if (body.remaining() < 1) {
                    return fail(ParseError::kInvalidAlphSize, chunk_start);
                }
                std::uint8_t alph_flags = 0;
                body.u8(alph_flags);
                if (options.reject_reserved_bits && (alph_flags & 0xf0u) != 0) {
                    return fail(ParseError::kAlphReservedBitsSet, chunk_start);
                }
                saw_alph = true;
                metadata.has_alpha = true;
                if (saw_vp8x && !metadata.vp8x_flags.has_alpha) {
                    warn(metadata, MetadataWarning::kAlphFlagInconsistent);
                }
            } else if (fourcc == kAnim) {
                if (saw_anim) {
                    return fail(ParseError::kDuplicateAnim, chunk_start);
                }
                if (!saw_vp8x) {
                    return fail(ParseError::kAnimBeforeVp8x, chunk_start);
                }
                if (saw_anmf) {
                    return fail(ParseError::kAnimAfterFrames, chunk_start);
                }
                if (chunk_size != 6) {
                    return fail(ParseError::kInvalidAnimSize, chunk_start);
                }
                std::uint32_t background = 0;
                std::uint16_t loop_count = 0;
                body.u32(background);
                body.u16(loop_count);
                saw_anim = true;
                metadata.background_color = background;
                metadata.loop_count = loop_count;
                if (!metadata.vp8x_flags.has_animation) {
                    warn(metadata, MetadataWarning::kAnimationFlagNotSet);
                }
            } else if (fourcc == kAnmf) {
                if (!saw_anim) {
                    return fail(ParseError::kAnmfWithoutAnim, chunk_start);
                }
                if (saw_vp8 || saw_vp8l) {
                    return fail(ParseError::kFramesAndTopLevelBitstream, chunk_start);
                }
                if (options.max_frames != 0 &&
                    metadata.frame_count >= options.max_frames) {
                    return fail(ParseError::kFrameLimitExceeded, chunk_start);
                }
                std::size_t frame_end = body_start + chunk_size;
                if (frame_end > container_end) {
                    return fail(ParseError::kChunkBodyOutOfBounds, chunk_start);
                }
                ParseResult frame_result =
                    parse_anmf(reader, chunk_size, chunk_start, options, metadata);
                if (frame_result.error != ParseError::kOk) {
                    return frame_result;
                }
                saw_anmf = true;
            } else if (fourcc == kIccp) {
                if (saw_iccp) {
                    return fail(ParseError::kDuplicateOptionalChunk, chunk_start);
                }
                if (options.require_vp8x_for_iccp) {
                    if (!saw_vp8x) {
                        return fail(ParseError::kIccpWithoutVp8x, chunk_start);
                    }
                    if (!metadata.vp8x_flags.has_icc_profile) {
                        warn(metadata, MetadataWarning::kIccpFlagNotSet);
                    }
                }
                saw_iccp = true;
                metadata.has_icc_profile = true;
            } else if (fourcc == kExif) {
                if (saw_exif) {
                    return fail(ParseError::kDuplicateOptionalChunk, chunk_start);
                }
                saw_exif = true;
                metadata.has_exif = true;
                if (saw_vp8x && !metadata.vp8x_flags.has_exif) {
                    warn(metadata, MetadataWarning::kExifFlagNotSet);
                }
            } else if (fourcc == kXmp) {
                if (saw_xmp) {
                    return fail(ParseError::kDuplicateOptionalChunk, chunk_start);
                }
                saw_xmp = true;
                metadata.has_xmp = true;
                if (saw_vp8x && !metadata.vp8x_flags.has_xmp) {
                    warn(metadata, MetadataWarning::kXmpFlagNotSet);
                }
            } else if (options.reject_unknown_chunks) {
                return fail(ParseError::kUnknownChunkRejected, chunk_start);
            }
        }

        if ((chunk_size & 1u) != 0) {
            if (reader.remaining() < 1) {
                return fail(ParseError::kMissingChunkPadding,
                            body_start + chunk_size);
            }
            std::uint8_t padding = 0;
            reader.u8(padding);
        }
    }

    if (!metadata.has_lossy_bitstream && !metadata.has_lossless_bitstream) {
        return fail(ParseError::kNoBitstreamChunk, reader.position());
    }
    if (saw_anmf && !saw_anim) {
        return fail(ParseError::kAnmfWithoutAnim, reader.position());
    }
    if (saw_anim && metadata.frame_count == 0) {
        return fail(ParseError::kNoBitstreamChunk, reader.position());
    }
    if (metadata.canvas_width == 0 || metadata.canvas_height == 0) {
        return fail(ParseError::kCanvasDimensionZero, reader.position());
    }

    ParseResult result;
    result.metadata = metadata;
    return result;
}

const char* parse_error_name(ParseError error) noexcept {
    switch (error) {
        case ParseError::kOk: return "ok";
        case ParseError::kTruncatedRiffHeader: return "truncated_riff_header";
        case ParseError::kInvalidRiffSignature: return "invalid_riff_signature";
        case ParseError::kInvalidRiffFormType: return "invalid_riff_form_type";
        case ParseError::kRiffSizeExceedsBuffer: return "riff_size_exceeds_buffer";
        case ParseError::kRiffDeclaredTruncated: return "riff_declared_truncated";
        case ParseError::kChunkHeaderOutOfBounds: return "chunk_header_out_of_bounds";
        case ParseError::kChunkBodyOutOfBounds: return "chunk_body_out_of_bounds";
        case ParseError::kMissingChunkPadding: return "missing_chunk_padding";
        case ParseError::kCursorOverflow: return "cursor_overflow";
        case ParseError::kDuplicateVp8: return "duplicate_vp8";
        case ParseError::kDuplicateVp8l: return "duplicate_vp8l";
        case ParseError::kDuplicateVp8x: return "duplicate_vp8x";
        case ParseError::kDuplicateAlph: return "duplicate_alph";
        case ParseError::kDuplicateAnim: return "duplicate_anim";
        case ParseError::kDuplicateAnmf: return "duplicate_anmf";
        case ParseError::kVp8AndVp8lBothPresent: return "vp8_and_vp8l_both_present";
        case ParseError::kVp8xNotFirst: return "vp8x_not_first";
        case ParseError::kAnimBeforeVp8x: return "anim_before_vp8x";
        case ParseError::kAnimAfterFrames: return "anim_after_frames";
        case ParseError::kAnmfWithoutAnim: return "anmf_without_anim";
        case ParseError::kAlphWithoutVp8x: return "alph_without_vp8x";
        case ParseError::kIccpWithoutVp8x: return "iccp_without_vp8x";
        case ParseError::kBitstreamAfterFrames: return "bitstream_after_frames";
        case ParseError::kFramesAndTopLevelBitstream:
            return "frames_and_top_level_bitstream";
        case ParseError::kDuplicateOptionalChunk: return "duplicate_optional_chunk";
        case ParseError::kUnknownChunkRejected: return "unknown_chunk_rejected";
        case ParseError::kInvalidVp8xSize: return "invalid_vp8x_size";
        case ParseError::kVp8xReservedBitsSet: return "vp8x_reserved_bits_set";
        case ParseError::kInvalidVp8Body: return "invalid_vp8_body";
        case ParseError::kInvalidVp8lBody: return "invalid_vp8l_body";
        case ParseError::kInvalidAlphSize: return "invalid_alph_size";
        case ParseError::kAlphReservedBitsSet: return "alph_reserved_bits_set";
        case ParseError::kInvalidAnimSize: return "invalid_anim_size";
        case ParseError::kInvalidAnmfSize: return "invalid_anmf_size";
        case ParseError::kAnmfReservedBitsSet: return "anmf_reserved_bits_set";
        case ParseError::kAnmfMissingBitstream: return "anmf_missing_bitstream";
        case ParseError::kCanvasDimensionZero: return "canvas_dimension_zero";
        case ParseError::kCanvasProductOverflow: return "canvas_product_overflow";
        case ParseError::kCanvasPixelLimitExceeded: return "canvas_pixel_limit_exceeded";
        case ParseError::kFrameGeometryOutOfBounds: return "frame_geometry_out_of_bounds";
        case ParseError::kCanvasDimensionMismatch: return "canvas_dimension_mismatch";
        case ParseError::kFrameDimensionMismatch: return "frame_dimension_mismatch";
        case ParseError::kFrameLimitExceeded: return "frame_limit_exceeded";
        case ParseError::kNoBitstreamChunk: return "no_bitstream_chunk";
        case ParseError::kEmptyInput: return "empty_input";
    }
    return "unknown_error";
}
}  // namespace webpguard
