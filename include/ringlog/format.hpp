#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace ringlog {

inline constexpr std::uint32_t kSectorSize = 512;
inline constexpr std::uint32_t kFrameHeaderSize = 128;
inline constexpr std::uint32_t kDescriptorSectorSlots = 2;
inline constexpr std::uint64_t kDescriptorAreaSize =
    static_cast<std::uint64_t>(kDescriptorSectorSlots) * kSectorSize;
inline constexpr std::uint64_t kTailGuardSize = kSectorSize;
inline constexpr std::uint64_t kDataStartOffset = kDescriptorAreaSize;

inline constexpr std::uint32_t kFrameMagic = 0x31474C52u; // "RLG1" in little endian
inline constexpr std::uint32_t kDescriptorMagic = 0x44534C52u; // "RLSD" in little endian
inline constexpr std::uint16_t kFrameVersion = 1;
inline constexpr std::uint16_t kDescriptorVersion = 1;

enum class FrameType : std::uint32_t {
    Data = 1,
    BoundaryGuard = 2,
};

inline constexpr std::uint32_t kFrameFlagActiveBoundary = 1u << 0;

struct FrameHeaderFields {
    std::uint32_t magic = kFrameMagic;
    std::uint16_t version = kFrameVersion;
    std::uint16_t header_size = kFrameHeaderSize;
    std::uint32_t flags = 0;
    std::uint64_t epoch = 0;
    std::uint64_t sequence = 0;
    std::uint32_t segment_id = 0;
    std::uint64_t segment_epoch = 0;
    std::uint32_t payload_length = 0;
    std::uint32_t payload_crc = 0;
    std::uint32_t header_crc = 0;
    std::uint32_t total_size = 0;
    FrameType frame_type = FrameType::Data;
};

struct SegmentDescriptor {
    std::uint64_t descriptor_sequence = 0;
    std::uint64_t epoch = 1;
    std::uint32_t segment_id = 0;
    std::uint32_t sector_size = kSectorSize;
    std::uint64_t capacity = 0;
    std::uint64_t data_start = kDataStartOffset;
    std::uint64_t data_end = 0;
    std::uint64_t last_sequence = 0;
    std::uint32_t state = 0;
    std::uint32_t flags = 0;
};

struct EncodeFrameOptions {
    FrameType frame_type = FrameType::Data;
    std::uint32_t flags = 0;
    std::uint64_t epoch = 0;
    std::uint64_t sequence = 0;
    std::uint32_t segment_id = 0;
    std::uint64_t segment_epoch = 0;
    std::span<const std::uint8_t> payload{};
};

enum class HeaderDecodeError {
    Ok,
    ShortHeader,
    BadMagic,
    BadVersion,
    BadHeaderSize,
    BadHeaderCrc,
    BadLayout,
    UnsupportedType,
};

std::uint32_t frame_total_size(std::uint32_t payload_length);

void encode_frame(std::span<std::uint8_t> output, const EncodeFrameOptions& options);

HeaderDecodeError decode_frame_header(const std::uint8_t* bytes, std::size_t length,
                                      FrameHeaderFields& header);

bool validate_frame_bytes(const std::uint8_t* frame, std::size_t available,
                          FrameHeaderFields& header);

void encode_segment_descriptor(std::span<std::uint8_t, kSectorSize> output,
                               const SegmentDescriptor& descriptor);

bool decode_segment_descriptor(const std::uint8_t* bytes, std::size_t length,
                               SegmentDescriptor& descriptor);

const char* header_decode_error_name(HeaderDecodeError error);

} // namespace ringlog
