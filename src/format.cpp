#include "ringlog/format.hpp"

#include "ringlog/byte_order.hpp"
#include "ringlog/crc32c.hpp"

#include <cstring>
#include <stdexcept>

namespace ringlog {
namespace {

constexpr std::size_t kOffsetMagic = 0;
constexpr std::size_t kOffsetVersion = 4;
constexpr std::size_t kOffsetHeaderSize = 6;
constexpr std::size_t kOffsetFlags = 8;
constexpr std::size_t kOffsetEpoch = 12;
constexpr std::size_t kOffsetSequence = 20;
constexpr std::size_t kOffsetSegmentId = 28;
constexpr std::size_t kOffsetSegmentEpoch = 32;
constexpr std::size_t kOffsetPayloadLength = 40;
constexpr std::size_t kOffsetPayloadCrc = 44;
constexpr std::size_t kOffsetHeaderCrc = 48;
constexpr std::size_t kOffsetTotalSize = 52;
constexpr std::size_t kOffsetFrameType = 56;

constexpr std::size_t kDescriptorOffsetMagic = 0;
constexpr std::size_t kDescriptorOffsetVersion = 4;
constexpr std::size_t kDescriptorOffsetSize = 6;
constexpr std::size_t kDescriptorOffsetCrc = 8;
constexpr std::size_t kDescriptorOffsetSequence = 12;
constexpr std::size_t kDescriptorOffsetEpoch = 20;
constexpr std::size_t kDescriptorOffsetSegmentId = 28;
constexpr std::size_t kDescriptorOffsetSectorSize = 32;
constexpr std::size_t kDescriptorOffsetCapacity = 36;
constexpr std::size_t kDescriptorOffsetDataStart = 44;
constexpr std::size_t kDescriptorOffsetDataEnd = 52;
constexpr std::size_t kDescriptorOffsetLastSequence = 60;
constexpr std::size_t kDescriptorOffsetState = 68;
constexpr std::size_t kDescriptorOffsetFlags = 72;

void require_range(bool condition, const char* message) {
    if (!condition) {
        throw std::invalid_argument(message);
    }
}

} // namespace

std::uint32_t frame_total_size(std::uint32_t payload_length) {
    return static_cast<std::uint32_t>(
        encoding::align_up(static_cast<std::uint64_t>(kFrameHeaderSize) + payload_length,
                           kSectorSize));
}

void encode_frame(std::span<std::uint8_t> output, const EncodeFrameOptions& options) {
    const std::uint32_t payload_length = static_cast<std::uint32_t>(options.payload.size());
    const std::uint32_t total_size = frame_total_size(payload_length);
    require_range(output.size() >= total_size, "frame output buffer is too small");
    require_range(total_size >= kSectorSize, "frame must occupy at least one sector");
    require_range((total_size % kSectorSize) == 0, "frame size must be sector aligned");
    require_range(options.epoch != 0, "frame epoch must be non-zero");
    require_range(options.frame_type == FrameType::Data ||
                       options.frame_type == FrameType::BoundaryGuard,
                   "unknown frame type");

    std::fill(output.begin(), output.begin() + total_size, std::uint8_t{0});

    std::uint8_t* header = output.data();
    encoding::put_u32(header + kOffsetMagic, kFrameMagic);
    encoding::put_u16(header + kOffsetVersion, kFrameVersion);
    encoding::put_u16(header + kOffsetHeaderSize, kFrameHeaderSize);
    encoding::put_u32(header + kOffsetFlags, options.flags);
    encoding::put_u64(header + kOffsetEpoch, options.epoch);
    encoding::put_u64(header + kOffsetSequence, options.sequence);
    encoding::put_u32(header + kOffsetSegmentId, options.segment_id);
    encoding::put_u64(header + kOffsetSegmentEpoch, options.segment_epoch);
    encoding::put_u32(header + kOffsetPayloadLength, payload_length);
    encoding::put_u32(header + kOffsetTotalSize, total_size);
    encoding::put_u32(header + kOffsetFrameType, static_cast<std::uint32_t>(options.frame_type));

    if (payload_length != 0) {
        std::memcpy(header + kFrameHeaderSize, options.payload.data(), payload_length);
        encoding::put_u32(header + kOffsetPayloadCrc,
                           crc32c::checksum(options.payload.data(), payload_length));
    }

    encoding::put_u32(header + kOffsetHeaderCrc, 0);
    const std::uint32_t header_crc = crc32c::checksum(header, kFrameHeaderSize);
    encoding::put_u32(header + kOffsetHeaderCrc, header_crc);
}

HeaderDecodeError decode_frame_header(const std::uint8_t* bytes, std::size_t length,
                                      FrameHeaderFields& header) {
    if (bytes == nullptr || length < kFrameHeaderSize) {
        return HeaderDecodeError::ShortHeader;
    }

    const std::uint32_t stored_crc = encoding::get_u32(bytes + kOffsetHeaderCrc);
    std::uint8_t normalized[kFrameHeaderSize];
    std::memcpy(normalized, bytes, kFrameHeaderSize);
    encoding::put_u32(normalized + kOffsetHeaderCrc, 0);
    if (crc32c::checksum(normalized, sizeof(normalized)) != stored_crc) {
        return HeaderDecodeError::BadHeaderCrc;
    }

    header = FrameHeaderFields{};
    header.magic = encoding::get_u32(bytes + kOffsetMagic);
    header.version = encoding::get_u16(bytes + kOffsetVersion);
    header.header_size = encoding::get_u16(bytes + kOffsetHeaderSize);
    header.flags = encoding::get_u32(bytes + kOffsetFlags);
    header.epoch = encoding::get_u64(bytes + kOffsetEpoch);
    header.sequence = encoding::get_u64(bytes + kOffsetSequence);
    header.segment_id = encoding::get_u32(bytes + kOffsetSegmentId);
    header.segment_epoch = encoding::get_u64(bytes + kOffsetSegmentEpoch);
    header.payload_length = encoding::get_u32(bytes + kOffsetPayloadLength);
    header.payload_crc = encoding::get_u32(bytes + kOffsetPayloadCrc);
    header.header_crc = stored_crc;
    header.total_size = encoding::get_u32(bytes + kOffsetTotalSize);
    header.frame_type = static_cast<FrameType>(encoding::get_u32(bytes + kOffsetFrameType));

    if (header.magic != kFrameMagic) {
        return HeaderDecodeError::BadMagic;
    }
    if (header.version != kFrameVersion) {
        return HeaderDecodeError::BadVersion;
    }
    if (header.header_size != kFrameHeaderSize) {
        return HeaderDecodeError::BadHeaderSize;
    }
    if (header.frame_type != FrameType::Data &&
        header.frame_type != FrameType::BoundaryGuard) {
        return HeaderDecodeError::UnsupportedType;
    }

    const std::uint32_t expected_total = frame_total_size(header.payload_length);
    if (header.total_size != expected_total || header.total_size < kSectorSize ||
        (header.total_size % kSectorSize) != 0 ||
        static_cast<std::uint64_t>(kFrameHeaderSize) + header.payload_length >
            header.total_size) {
        return HeaderDecodeError::BadLayout;
    }
    return HeaderDecodeError::Ok;
}

bool validate_frame_bytes(const std::uint8_t* frame, std::size_t available,
                          FrameHeaderFields& header) {
    if (decode_frame_header(frame, available, header) != HeaderDecodeError::Ok) {
        return false;
    }
    if (available < header.total_size) {
        return false;
    }
    if (header.payload_length != 0) {
        const std::uint8_t* payload = frame + kFrameHeaderSize;
        if (crc32c::checksum(payload, header.payload_length) != header.payload_crc) {
            return false;
        }
    }
    return true;
}

void encode_segment_descriptor(std::span<std::uint8_t, kSectorSize> output,
                               const SegmentDescriptor& descriptor) {
    require_range(output.size() == kSectorSize, "descriptor must be one sector");
    require_range(descriptor.capacity >= 3 * kSectorSize, "segment capacity is too small");
    require_range(descriptor.sector_size == kSectorSize, "only 512-byte sectors are supported");
    require_range(descriptor.data_start == kDescriptorAreaSize, "invalid data start");
    require_range(descriptor.data_end == descriptor.capacity - kTailGuardSize,
                  "invalid data end");
    require_range(descriptor.epoch != 0, "descriptor epoch must be non-zero");

    std::fill(output.begin(), output.end(), std::uint8_t{0});
    std::uint8_t* bytes = output.data();
    encoding::put_u32(bytes + kDescriptorOffsetMagic, kDescriptorMagic);
    encoding::put_u16(bytes + kDescriptorOffsetVersion, kDescriptorVersion);
    encoding::put_u16(bytes + kDescriptorOffsetSize, kSectorSize);
    encoding::put_u64(bytes + kDescriptorOffsetSequence, descriptor.descriptor_sequence);
    encoding::put_u64(bytes + kDescriptorOffsetEpoch, descriptor.epoch);
    encoding::put_u32(bytes + kDescriptorOffsetSegmentId, descriptor.segment_id);
    encoding::put_u32(bytes + kDescriptorOffsetSectorSize, descriptor.sector_size);
    encoding::put_u64(bytes + kDescriptorOffsetCapacity, descriptor.capacity);
    encoding::put_u64(bytes + kDescriptorOffsetDataStart, descriptor.data_start);
    encoding::put_u64(bytes + kDescriptorOffsetDataEnd, descriptor.data_end);
    encoding::put_u64(bytes + kDescriptorOffsetLastSequence, descriptor.last_sequence);
    encoding::put_u32(bytes + kDescriptorOffsetState, descriptor.state);
    encoding::put_u32(bytes + kDescriptorOffsetFlags, descriptor.flags);

    encoding::put_u32(bytes + kDescriptorOffsetCrc, 0);
    encoding::put_u32(bytes + kDescriptorOffsetCrc,
                     crc32c::checksum(bytes, kSectorSize));
}

bool decode_segment_descriptor(const std::uint8_t* bytes, std::size_t length,
                              SegmentDescriptor& descriptor) {
    if (bytes == nullptr || length < kSectorSize) {
        return false;
    }

    const std::uint32_t stored_crc = encoding::get_u32(bytes + kDescriptorOffsetCrc);
    std::uint8_t normalized[kSectorSize];
    std::memcpy(normalized, bytes, kSectorSize);
    encoding::put_u32(normalized + kDescriptorOffsetCrc, 0);
    if (crc32c::checksum(normalized, sizeof(normalized)) != stored_crc) {
        return false;
    }
    if (encoding::get_u32(bytes + kDescriptorOffsetMagic) != kDescriptorMagic ||
        encoding::get_u16(bytes + kDescriptorOffsetVersion) != kDescriptorVersion ||
        encoding::get_u16(bytes + kDescriptorOffsetSize) != kSectorSize) {
        return false;
    }

    descriptor = SegmentDescriptor{};
    descriptor.descriptor_sequence = encoding::get_u64(bytes + kDescriptorOffsetSequence);
    descriptor.epoch = encoding::get_u64(bytes + kDescriptorOffsetEpoch);
    descriptor.segment_id = encoding::get_u32(bytes + kDescriptorOffsetSegmentId);
    descriptor.sector_size = encoding::get_u32(bytes + kDescriptorOffsetSectorSize);
    descriptor.capacity = encoding::get_u64(bytes + kDescriptorOffsetCapacity);
    descriptor.data_start = encoding::get_u64(bytes + kDescriptorOffsetDataStart);
    descriptor.data_end = encoding::get_u64(bytes + kDescriptorOffsetDataEnd);
    descriptor.last_sequence = encoding::get_u64(bytes + kDescriptorOffsetLastSequence);
    descriptor.state = encoding::get_u32(bytes + kDescriptorOffsetState);
    descriptor.flags = encoding::get_u32(bytes + kDescriptorOffsetFlags);

    return descriptor.epoch != 0 && descriptor.sector_size == kSectorSize &&
           descriptor.capacity >= 3 * kSectorSize &&
           descriptor.data_start == kDescriptorAreaSize &&
           descriptor.data_end == descriptor.capacity - kTailGuardSize;
}

const char* header_decode_error_name(HeaderDecodeError error) {
    switch (error) {
    case HeaderDecodeError::Ok: return "ok";
    case HeaderDecodeError::ShortHeader: return "short-header";
    case HeaderDecodeError::BadMagic: return "bad-magic";
    case HeaderDecodeError::BadVersion: return "bad-version";
    case HeaderDecodeError::BadHeaderSize: return "bad-header-size";
    case HeaderDecodeError::BadHeaderCrc: return "bad-header-crc";
    case HeaderDecodeError::BadLayout: return "bad-layout";
    case HeaderDecodeError::UnsupportedType: return "unsupported-type";
    }
    return "unknown";
}

} // namespace ringlog
