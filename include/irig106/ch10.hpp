// IRIG 106 Chapter 10 streaming packet codec.
//
// The decoder is deliberately allocation-free and keeps all stream state in a
// fixed-size object.  A single Decoder is bounded by
// kDecoderBufferCapacity + sequence tracking + a few counters.  A Decoder may
// be used by one thread at a time; independent Decoder instances never share
// mutable state and can be used concurrently.
#ifndef IRIG106_CH10_HPP
#define IRIG106_CH10_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace irig106::ch10 {

inline constexpr std::uint16_t kSyncPattern = 0xEB25u;
inline constexpr std::size_t kPrimaryHeaderSize = 24u;
inline constexpr std::size_t kSecondaryHeaderSize = 12u;

// A packet needs to be assembled before its trailer checksum can be verified.
// This is the hard per-decoder packet bound.  It keeps a Decoder below 128 KiB
// while covering normal telemetry packets; larger packets are rejected as
// oversized and the stream is re-synchronised.
inline constexpr std::size_t kDecoderBufferCapacity = 112u * 1024u;

enum class DataChecksumKind : std::uint8_t {
  None = 0,
  Bits8 = 1,
  Bits16 = 2,
  Bits32 = 3,
};

inline constexpr std::size_t data_checksum_size(DataChecksumKind kind) noexcept {
  switch (kind) {
    case DataChecksumKind::None:
      return 0;
    case DataChecksumKind::Bits8:
      return 1;
    case DataChecksumKind::Bits16:
      return 2;
    case DataChecksumKind::Bits32:
      return 4;
  }
  return 0;
}

enum class ErrorCode : std::uint8_t {
  InvalidPacketLength = 1,
  PacketTooLarge,
  MisalignedPacketLength,
  InvalidPacketFlags,
  InvalidDataLength,
  InvalidFillerLength,
  InvalidFillerByte,
  HeaderChecksumMismatch,
  SecondaryHeaderChecksumMismatch,
  DataChecksumMismatch,
  TruncatedPacket,
};

inline constexpr std::string_view to_string(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::InvalidPacketLength:
      return "invalid packet length";
    case ErrorCode::PacketTooLarge:
      return "packet exceeds decoder bound";
    case ErrorCode::MisalignedPacketLength:
      return "packet length is not 4-byte aligned";
    case ErrorCode::InvalidPacketFlags:
      return "invalid packet flags";
    case ErrorCode::InvalidDataLength:
      return "data length does not close packet";
    case ErrorCode::InvalidFillerLength:
      return "filler length is not alignment-only";
    case ErrorCode::InvalidFillerByte:
      return "filler byte is not 0x00 or 0xFF";
    case ErrorCode::HeaderChecksumMismatch:
      return "header checksum mismatch";
    case ErrorCode::SecondaryHeaderChecksumMismatch:
      return "secondary header checksum mismatch";
    case ErrorCode::DataChecksumMismatch:
      return "data checksum mismatch";
    case ErrorCode::TruncatedPacket:
      return "truncated packet";
  }
  return "unknown";
}

namespace detail {

[[nodiscard]] inline std::uint16_t load_be16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(p[0]) << 8u) |
      static_cast<std::uint16_t>(p[1]));
}

[[nodiscard]] inline std::uint32_t load_be32(const std::uint8_t* p) noexcept {
  return (static_cast<std::uint32_t>(p[0]) << 24u) |
         (static_cast<std::uint32_t>(p[1]) << 16u) |
         (static_cast<std::uint32_t>(p[2]) << 8u) |
         static_cast<std::uint32_t>(p[3]);
}

[[nodiscard]] inline std::uint64_t load_be48(const std::uint8_t* p) noexcept {
  std::uint64_t value = 0;
  for (unsigned i = 0; i < 6; ++i) {
    value = (value << 8u) | static_cast<std::uint64_t>(p[i]);
  }
  return value;
}

inline void store_be16(std::uint8_t* p, std::uint16_t value) noexcept {
  p[0] = static_cast<std::uint8_t>(value >> 8u);
  p[1] = static_cast<std::uint8_t>(value);
}

inline void store_be32(std::uint8_t* p, std::uint32_t value) noexcept {
  p[0] = static_cast<std::uint8_t>(value >> 24u);
  p[1] = static_cast<std::uint8_t>(value >> 16u);
  p[2] = static_cast<std::uint8_t>(value >> 8u);
  p[3] = static_cast<std::uint8_t>(value);
}

inline void store_be48(std::uint8_t* p, std::uint64_t value) noexcept {
  for (unsigned i = 0; i < 6; ++i) {
    p[5u - i] = static_cast<std::uint8_t>(value >> (8u * i));
  }
}

[[nodiscard]] inline std::uint16_t sum_be16(const std::uint8_t* p,
                                            std::size_t bytes) noexcept {
  std::uint16_t sum = 0;
  for (std::size_t i = 0; i + 1 < bytes; i += 2) {
    sum = static_cast<std::uint16_t>(sum + load_be16(p + i));
  }
  return sum;
}

[[nodiscard]] inline std::uint8_t sum_bytes(const std::uint8_t* p,
                                            std::size_t bytes) noexcept {
  std::uint8_t sum = 0;
  for (std::size_t i = 0; i < bytes; ++i) {
    sum = static_cast<std::uint8_t>(sum + p[i]);
  }
  return sum;
}

[[nodiscard]] inline std::uint32_t sum_be32(const std::uint8_t* p,
                                            std::size_t bytes) noexcept {
  std::uint32_t sum = 0;
  for (std::size_t i = 0; i + 3 < bytes; i += 4) {
    sum += load_be32(p + i);
  }
  return sum;
}

}  // namespace detail

[[nodiscard]] inline std::uint16_t header_checksum(
    std::span<const std::uint8_t> header) noexcept {
  if (header.size() < kPrimaryHeaderSize) {
    return 0;
  }
  return detail::sum_be16(header.data(), kPrimaryHeaderSize - 2u);
}

[[nodiscard]] inline std::uint16_t secondary_header_checksum(
    std::span<const std::uint8_t> secondary_header) noexcept {
  if (secondary_header.size() < kSecondaryHeaderSize) {
    return 0;
  }
  return detail::sum_be16(secondary_header.data(), kSecondaryHeaderSize - 2u);
}

[[nodiscard]] inline std::uint32_t data_checksum(
    std::span<const std::uint8_t> bytes, DataChecksumKind kind) noexcept {
  switch (kind) {
    case DataChecksumKind::None:
      return 0;
    case DataChecksumKind::Bits8:
      return detail::sum_bytes(bytes.data(), bytes.size());
    case DataChecksumKind::Bits16:
      return detail::sum_be16(bytes.data(), bytes.size());
    case DataChecksumKind::Bits32:
      return detail::sum_be32(bytes.data(), bytes.size());
  }
  return 0;
}

struct PacketHeader {
  std::uint16_t sync = 0;
  std::uint16_t channel_id = 0;
  std::uint32_t packet_length = 0;
  std::uint32_t data_length = 0;
  std::uint8_t data_version = 0;
  std::uint8_t sequence_number = 0;
  std::uint8_t packet_flags = 0;
  std::uint8_t data_type = 0;
  std::uint64_t relative_time = 0;  // 48-bit, 10 MHz ticks
  std::uint16_t header_checksum = 0;

  [[nodiscard]] constexpr bool has_secondary_header() const noexcept {
    return (packet_flags & 0x80u) != 0;
  }

  [[nodiscard]] constexpr bool secondary_time_source() const noexcept {
    return (packet_flags & 0x40u) != 0;
  }

  [[nodiscard]] constexpr bool rtc_sync_error() const noexcept {
    return (packet_flags & 0x20u) != 0;
  }

  [[nodiscard]] constexpr bool data_overflow() const noexcept {
    return (packet_flags & 0x10u) != 0;
  }

  [[nodiscard]] constexpr DataChecksumKind data_checksum_kind() const noexcept {
    return static_cast<DataChecksumKind>(packet_flags & 0x03u);
  }

  [[nodiscard]] constexpr std::size_t data_checksum_size() const noexcept {
    return ch10::data_checksum_size(data_checksum_kind());
  }
};

struct PacketView {
  PacketHeader header;
  std::span<const std::uint8_t> packet;            // complete packet
  std::span<const std::uint8_t> primary_header;    // 24 bytes
  std::span<const std::uint8_t> secondary_header;  // 12 bytes or empty
  std::span<const std::uint8_t> data;              // data_length bytes
  std::span<const std::uint8_t> filler;            // alignment bytes
  std::span<const std::uint8_t> data_checksum;     // 0/1/2/4 bytes
  std::uint64_t stream_offset = 0;                 // offset of 0xEB25
  bool sequence_continuous = true;
  std::uint8_t sequence_gap = 0;  // forward missing count; >127 = duplicate/reorder
};

struct DecodeError {
  ErrorCode code = ErrorCode::InvalidPacketLength;
  std::uint64_t stream_offset = 0;
  std::uint32_t packet_length = 0;
  std::uint32_t data_length = 0;
  std::uint16_t channel_id = 0;
  std::uint32_t expected = 0;
  std::uint32_t actual = 0;
  std::uint32_t available_bytes = 0;
};

struct DecodeStats {
  std::uint64_t bytes_fed = 0;
  std::uint64_t bytes_consumed = 0;
  std::uint64_t packets_decoded = 0;
  std::uint64_t packets_rejected = 0;
  std::uint64_t errors_reported = 0;
  std::uint64_t sync_bytes_skipped = 0;
  std::uint64_t header_checksum_errors = 0;
  std::uint64_t secondary_checksum_errors = 0;
  std::uint64_t data_checksum_errors = 0;
  std::uint64_t sequence_discontinuities = 0;
  std::uint64_t sequence_packets_lost = 0;
  std::uint64_t truncated_bytes = 0;
};

struct DecoderOptions {
  // 0 means "use kDecoderBufferCapacity".
  std::uint32_t max_packet_length =
      static_cast<std::uint32_t>(kDecoderBufferCapacity);
  bool require_4byte_packet_length = true;

  // IRIG filler is normally only the 0..3 bytes needed for 32-bit alignment.
  // Set this for recorders that deliberately use a larger fixed filler area.
  bool allow_extended_filler = false;
  bool validate_filler_bytes = false;
  bool validate_header_checksum = true;
  bool validate_secondary_checksum = true;
  bool validate_data_checksum = true;
  bool strict_packet_flags = true;
  bool track_sequence_numbers = true;
};

struct FeedResult {
  std::uint64_t input_bytes = 0;
  std::uint64_t packets_decoded = 0;
  std::uint64_t errors = 0;
  std::uint64_t bytes_buffered = 0;
};

using PacketCallback = std::function<void(const PacketView&)>;
using ErrorCallback = std::function<void(const DecodeError&)>;

class Decoder {
 public:
  static constexpr std::size_t BufferCapacity = kDecoderBufferCapacity;

  explicit Decoder(DecoderOptions options = {}) noexcept : options_(options) {
    if (options_.max_packet_length == 0 ||
        options_.max_packet_length > BufferCapacity) {
      options_.max_packet_length = static_cast<std::uint32_t>(BufferCapacity);
    }
    if (options_.max_packet_length < kPrimaryHeaderSize) {
      options_.max_packet_length =
          static_cast<std::uint32_t>(kPrimaryHeaderSize);
    }
  }

  Decoder(const Decoder&) = delete;
  Decoder& operator=(const Decoder&) = delete;

  void reset() noexcept {
    buffer_length_ = 0;
    stream_position_ = 0;
    stats_ = {};
    sequence_table_ = {};
  }

  [[nodiscard]] const DecoderOptions& options() const noexcept {
    return options_;
  }

  [[nodiscard]] const DecodeStats& stats() const noexcept { return stats_; }

  [[nodiscard]] std::size_t buffered_bytes() const noexcept {
    return buffer_length_;
  }

  FeedResult feed(std::span<const std::uint8_t> input,
                  const PacketCallback& on_packet,
                  const ErrorCallback& on_error = {}) {
    const std::uint64_t packets_before = stats_.packets_decoded;
    const std::uint64_t errors_before = stats_.errors_reported;
    stats_.bytes_fed += input.size();

    std::size_t offset = 0;
    while (offset < input.size()) {
      if (buffer_length_ != 0) {
        const std::size_t space = BufferCapacity - buffer_length_;
        const std::size_t take =
            std::min(space, input.size() - static_cast<std::size_t>(offset));
        std::memcpy(buffer_.data() + buffer_length_, input.data() + offset,
                    take);
        buffer_length_ += take;
        offset += take;
        process_buffered(on_packet, on_error);
        // process_buffered always makes progress when the buffer is full.
      } else {
        process_direct(input.data() + offset, input.size() - offset, on_packet,
                       on_error);
        offset = input.size();
      }
    }

    stats_.bytes_consumed = stream_position_;
    return FeedResult{input.size(),
                      stats_.packets_decoded - packets_before,
                      stats_.errors_reported - errors_before,
                      buffer_length_};
  }

  FeedResult feed(const std::uint8_t* data, std::size_t size,
                  const PacketCallback& on_packet,
                  const ErrorCallback& on_error = {}) {
    return feed(std::span<const std::uint8_t>(data, size), on_packet, on_error);
  }

  FeedResult finish(const ErrorCallback& on_error = {}) {
    const std::uint64_t packets_before = stats_.packets_decoded;
    const std::uint64_t errors_before = stats_.errors_reported;

    if (buffer_length_ != 0) {
      const std::size_t sync_index = find_sync(buffer_.data(), buffer_length_);
      const bool lone_sync =
          sync_index == npos && buffer_[buffer_length_ - 1] == 0xEBu;
      if (sync_index != npos || lone_sync) {
        const std::size_t start = sync_index == npos ? buffer_length_ - 1
                                                     : sync_index;
        if (start != 0) {
          stats_.sync_bytes_skipped += start;
        }
        const std::size_t available = buffer_length_ - start;
        std::uint32_t declared_length = 0;
        if (available >= 8) {
          declared_length = detail::load_be32(buffer_.data() + start + 4);
        }
        stats_.truncated_bytes += available;
        report_error(ErrorCode::TruncatedPacket, stream_position_ + start,
                     declared_length, 0, 0, 0, 0,
                     static_cast<std::uint32_t>(available), false, on_error);
      } else {
        stats_.sync_bytes_skipped += buffer_length_;
      }
      stream_position_ += buffer_length_;
      buffer_length_ = 0;
    }

    stats_.bytes_consumed = stream_position_;
    return FeedResult{0, stats_.packets_decoded - packets_before,
                      stats_.errors_reported - errors_before, 0};
  }

 private:
  static constexpr std::size_t npos = std::numeric_limits<std::size_t>::max();

  struct SequenceEntry {
    std::uint16_t channel_id = 0;
    std::uint8_t last_sequence = 0;
    bool used = false;
  };

  enum class Decision {
    Emitted,
    ResyncOneByte,
    SkipPacket,
  };

  [[nodiscard]] static std::size_t find_sync(const std::uint8_t* data,
                                             std::size_t size) noexcept {
    std::size_t i = 0;
    while (i + 1 < size) {
      const void* found = std::memchr(data + i, 0xEB, size - i);
      if (found == nullptr) {
        return npos;
      }
      const auto index =
          static_cast<std::size_t>(static_cast<const std::uint8_t*>(found) -
                                   data);
      if (index + 1 < size && data[index + 1] == 0x25u) {
        return index;
      }
      i = index + 1;
    }
    return npos;
  }

  [[nodiscard]] static PacketHeader parse_header(
      const std::uint8_t* p) noexcept {
    PacketHeader h;
    h.sync = detail::load_be16(p);
    h.channel_id = detail::load_be16(p + 2);
    h.packet_length = detail::load_be32(p + 4);
    h.data_length = detail::load_be32(p + 8);
    h.data_version = p[12];
    h.sequence_number = p[13];
    h.packet_flags = p[14];
    h.data_type = p[15];
    h.relative_time = detail::load_be48(p + 16);
    h.header_checksum = detail::load_be16(p + 22);
    return h;
  }

  [[nodiscard]] bool packet_length_plausible(
      std::uint32_t length) const noexcept {
    return length >= kPrimaryHeaderSize &&
           length <= options_.max_packet_length &&
           (!options_.require_4byte_packet_length || (length & 3u) == 0);
  }

  void process_direct(const std::uint8_t* data, std::size_t size,
                      const PacketCallback& on_packet,
                      const ErrorCallback& on_error) {
    std::size_t offset = 0;
    while (true) {
      const std::size_t sync_index = find_sync(data + offset, size - offset);
      if (sync_index == npos) {
        std::size_t remaining = size - offset;
        if (remaining != 0 && data[size - 1] == 0xEBu) {
          --remaining;
          if (remaining != 0) {
            stats_.sync_bytes_skipped += remaining;
            stream_position_ += remaining;
          }
          buffer_[0] = 0xEBu;
          buffer_length_ = 1;
        } else {
          stats_.sync_bytes_skipped += remaining;
          stream_position_ += remaining;
        }
        return;
      }

      if (sync_index != 0) {
        stats_.sync_bytes_skipped += sync_index;
        stream_position_ += sync_index;
        offset += sync_index;
      }

      const std::size_t remaining = size - offset;
      if (remaining < kPrimaryHeaderSize) {
        std::memcpy(buffer_.data(), data + offset, remaining);
        buffer_length_ = remaining;
        return;
      }

      const std::uint32_t packet_length =
          detail::load_be32(data + offset + 4);
      if (!packet_length_plausible(packet_length)) {
        report_length_error(data + offset, packet_length, remaining, on_error);
        ++offset;
        ++stream_position_;
        continue;
      }

      if (remaining < packet_length) {
        PacketHeader header;
        std::size_t secondary_bytes = 0;
        std::size_t checksum_bytes = 0;
        std::size_t filler_length = 0;
        Decision failure = Decision::SkipPacket;
        if (!inspect_header(data + offset, packet_length, header,
                            secondary_bytes, checksum_bytes, filler_length,
                            failure, on_error)) {
          ++offset;
          ++stream_position_;
          continue;
        }
        std::memcpy(buffer_.data(), data + offset, remaining);
        buffer_length_ = remaining;
        return;
      }

      const Decision decision =
          evaluate_packet(data + offset, packet_length, on_packet, on_error);
      if (decision == Decision::ResyncOneByte) {
        ++offset;
        ++stream_position_;
      } else {
        offset += packet_length;
        stream_position_ += packet_length;
      }
    }
  }

  void process_buffered(const PacketCallback& on_packet,
                        const ErrorCallback& on_error) {
    while (buffer_length_ != 0) {
      const std::size_t sync_index = find_sync(buffer_.data(), buffer_length_);
      if (sync_index == npos) {
        const std::size_t keep =
            buffer_[buffer_length_ - 1] == 0xEBu ? 1u : 0u;
        const std::size_t discard = buffer_length_ - keep;
        if (discard != 0) {
          stats_.sync_bytes_skipped += discard;
          consume_buffered(discard);
        }
        return;
      }
      if (sync_index != 0) {
        stats_.sync_bytes_skipped += sync_index;
        consume_buffered(sync_index);
      }

      if (buffer_length_ < kPrimaryHeaderSize) {
        return;
      }

      const std::uint32_t packet_length =
          detail::load_be32(buffer_.data() + 4);
      if (!packet_length_plausible(packet_length)) {
        report_length_error(buffer_.data(), packet_length, buffer_length_,
                            on_error);
        consume_buffered(1);
        continue;
      }

      if (buffer_length_ < packet_length) {
        PacketHeader header;
        std::size_t secondary_bytes = 0;
        std::size_t checksum_bytes = 0;
        std::size_t filler_length = 0;
        Decision failure = Decision::SkipPacket;
        if (!inspect_header(buffer_.data(), packet_length, header,
                            secondary_bytes, checksum_bytes, filler_length,
                            failure, on_error)) {
          consume_buffered(1);
          continue;
        }
        return;
      }

      const Decision decision =
          evaluate_packet(buffer_.data(), packet_length, on_packet, on_error);
      consume_buffered(decision == Decision::ResyncOneByte ? 1u : packet_length);
    }
  }

  Decision evaluate_packet(const std::uint8_t* packet,
                           std::uint32_t packet_length,
                           const PacketCallback& on_packet,
                           const ErrorCallback& on_error) {
    PacketHeader header;
    std::size_t secondary_bytes = 0;
    std::size_t checksum_bytes = 0;
    std::size_t filler_length = 0;
    Decision failure = Decision::SkipPacket;
    if (!inspect_header(packet, packet_length, header, secondary_bytes,
                        checksum_bytes, filler_length, failure, on_error)) {
      return failure;
    }

    const bool secondary = header.has_secondary_header();
    const std::size_t body_offset = kPrimaryHeaderSize + secondary_bytes;
    const std::size_t data_offset = body_offset;
    const std::size_t filler_offset = data_offset + header.data_length;
    const std::size_t checksum_offset = packet_length - checksum_bytes;

    if (options_.validate_filler_bytes) {
      for (std::size_t i = 0; i < filler_length; ++i) {
        const std::uint8_t byte = packet[filler_offset + i];
        if (byte != 0x00u && byte != 0xFFu) {
          report_error(ErrorCode::InvalidFillerByte, stream_position_,
                       packet_length, header.data_length, header.channel_id, 0,
                       byte, packet_length, true, on_error);
          return Decision::SkipPacket;
        }
      }
    }

    if (secondary && options_.validate_secondary_checksum) {
      const std::uint16_t expected =
          detail::load_be16(packet + kPrimaryHeaderSize +
                            kSecondaryHeaderSize - 2u);
      const std::uint16_t actual =
          detail::sum_be16(packet + kPrimaryHeaderSize,
                           kSecondaryHeaderSize - 2u);
      if (expected != actual) {
        ++stats_.secondary_checksum_errors;
        report_error(ErrorCode::SecondaryHeaderChecksumMismatch,
                     stream_position_, packet_length, header.data_length,
                     header.channel_id, expected, actual, packet_length, true,
                     on_error);
        return Decision::SkipPacket;
      }
    }

    if (checksum_bytes != 0 && options_.validate_data_checksum) {
      const std::uint32_t expected =
          checksum_bytes == 1
              ? static_cast<std::uint32_t>(packet[checksum_offset])
              : (checksum_bytes == 2
                     ? static_cast<std::uint32_t>(
                           detail::load_be16(packet + checksum_offset))
                     : detail::load_be32(packet + checksum_offset));
      const std::uint32_t actual =
          data_checksum(std::span<const std::uint8_t>(packet + body_offset,
                                                      checksum_offset -
                                                          body_offset),
                        header.data_checksum_kind());
      if (expected != actual) {
        ++stats_.data_checksum_errors;
        report_error(ErrorCode::DataChecksumMismatch, stream_position_,
                     packet_length, header.data_length, header.channel_id,
                     expected, actual, packet_length, true, on_error);
        return Decision::SkipPacket;
      }
    }

    PacketView view;
    view.header = header;
    view.packet = std::span<const std::uint8_t>(packet, packet_length);
    view.primary_header =
        std::span<const std::uint8_t>(packet, kPrimaryHeaderSize);
    view.secondary_header =
        secondary ? std::span<const std::uint8_t>(
                        packet + kPrimaryHeaderSize, kSecondaryHeaderSize)
                  : std::span<const std::uint8_t>{};
    view.data = std::span<const std::uint8_t>(packet + data_offset,
                                              header.data_length);
    view.filler =
        std::span<const std::uint8_t>(packet + filler_offset, filler_length);
    view.data_checksum = std::span<const std::uint8_t>(packet + checksum_offset,
                                                       checksum_bytes);
    view.stream_offset = stream_position_;

    if (options_.track_sequence_numbers) {
      update_sequence(view);
    }

    ++stats_.packets_decoded;
    if (on_packet) {
      on_packet(view);
    }
    return Decision::Emitted;
  }

  bool inspect_header(const std::uint8_t* packet,
                      std::uint32_t packet_length, PacketHeader& header,
                      std::size_t& secondary_bytes,
                      std::size_t& checksum_bytes,
                      std::size_t& filler_length, Decision& failure,
                      const ErrorCallback& on_error) {
    header = parse_header(packet);
    const std::uint32_t actual_header_checksum =
        detail::sum_be16(packet, kPrimaryHeaderSize - 2u);

    if (options_.validate_header_checksum &&
        actual_header_checksum != header.header_checksum) {
      ++stats_.header_checksum_errors;
      report_error(ErrorCode::HeaderChecksumMismatch, stream_position_,
                   packet_length, header.data_length, header.channel_id,
                   header.header_checksum, actual_header_checksum,
                   packet_length, true, on_error);
      failure = Decision::ResyncOneByte;
      return false;
    }

    const bool secondary = header.has_secondary_header();
    secondary_bytes = secondary ? kSecondaryHeaderSize : 0u;
    checksum_bytes = header.data_checksum_size();

    if (options_.strict_packet_flags && header.secondary_time_source() &&
        !secondary) {
      report_error(ErrorCode::InvalidPacketFlags, stream_position_,
                   packet_length, header.data_length, header.channel_id, 0, 0,
                   packet_length, true, on_error);
      failure = Decision::ResyncOneByte;
      return false;
    }

    const std::uint64_t minimum_length =
        static_cast<std::uint64_t>(kPrimaryHeaderSize) + secondary_bytes +
        header.data_length + checksum_bytes;
    if (minimum_length > packet_length) {
      report_error(ErrorCode::InvalidDataLength, stream_position_,
                   packet_length, header.data_length, header.channel_id, 0, 0,
                   packet_length, true, on_error);
      failure = Decision::ResyncOneByte;
      return false;
    }

    filler_length = static_cast<std::size_t>(packet_length - minimum_length);
    if (!options_.allow_extended_filler && filler_length > 3u) {
      report_error(ErrorCode::InvalidFillerLength, stream_position_,
                   packet_length, header.data_length, header.channel_id, 0, 0,
                   packet_length, true, on_error);
      failure = Decision::ResyncOneByte;
      return false;
    }
    return true;
  }

  void update_sequence(PacketView& view) noexcept {
    SequenceEntry* entry = find_sequence_entry(view.header.channel_id);
    if (entry == nullptr) {
      view.sequence_continuous = false;
      return;
    }

    if (entry->used) {
      const std::uint8_t expected =
          static_cast<std::uint8_t>(entry->last_sequence + 1u);
      if (view.header.sequence_number != expected) {
        const std::uint8_t missing = static_cast<std::uint8_t>(
            view.header.sequence_number - expected);
        view.sequence_continuous = false;
        view.sequence_gap = missing;
        ++stats_.sequence_discontinuities;
        if (missing < 128u) {
          stats_.sequence_packets_lost += missing;
        }
      }
    }

    entry->channel_id = view.header.channel_id;
    entry->last_sequence = view.header.sequence_number;
    entry->used = true;
  }

  [[nodiscard]] SequenceEntry* find_sequence_entry(
      std::uint16_t channel_id) noexcept {
    constexpr std::size_t kEntries = sequence_table_.size();
    constexpr std::size_t kMask = kEntries - 1;
    std::size_t index = (static_cast<std::size_t>(channel_id) * 2654435761u) &
                        kMask;
    for (std::size_t probe = 0; probe < kEntries; ++probe) {
      SequenceEntry& entry = sequence_table_[(index + probe) & kMask];
      if (!entry.used || entry.channel_id == channel_id) {
        return &entry;
      }
    }
    return nullptr;
  }

  void report_length_error(const std::uint8_t* packet,
                           std::uint32_t packet_length,
                           std::size_t available,
                           const ErrorCallback& on_error) {
    ErrorCode code = ErrorCode::InvalidPacketLength;
    if (packet_length > options_.max_packet_length) {
      code = ErrorCode::PacketTooLarge;
    } else if (packet_length >= kPrimaryHeaderSize &&
               options_.require_4byte_packet_length &&
               (packet_length & 3u) != 0) {
      code = ErrorCode::MisalignedPacketLength;
    }
    const std::uint16_t channel_id =
        available >= 4 ? detail::load_be16(packet + 2) : 0;
    report_error(code, stream_position_, packet_length, 0, channel_id, 0,
                 packet_length,
                 static_cast<std::uint32_t>(kPrimaryHeaderSize),
                 true, on_error);
  }

  void report_error(ErrorCode code, std::uint64_t stream_offset,
                    std::uint32_t packet_length, std::uint32_t data_length,
                    std::uint16_t channel_id, std::uint32_t expected,
                    std::uint32_t actual, std::uint32_t available,
                    bool rejected, const ErrorCallback& on_error) {
    ++stats_.errors_reported;
    if (rejected) {
      ++stats_.packets_rejected;
    }
    if (!on_error) {
      return;
    }
    DecodeError error;
    error.code = code;
    error.stream_offset = stream_offset;
    error.packet_length = packet_length;
    error.data_length = data_length;
    error.channel_id = channel_id;
    error.expected = expected;
    error.actual = actual;
    error.available_bytes = available;
    on_error(error);
  }

  void consume_buffered(std::size_t count) noexcept {
    buffer_length_ -= count;
    stream_position_ += count;
    if (buffer_length_ != 0) {
      std::memmove(buffer_.data(), buffer_.data() + count, buffer_length_);
    }
  }

  DecoderOptions options_{};
  std::array<std::uint8_t, BufferCapacity> buffer_{};
  std::size_t buffer_length_ = 0;
  std::uint64_t stream_position_ = 0;
  DecodeStats stats_{};
  std::array<SequenceEntry, 1024> sequence_table_{};
};

static_assert(sizeof(Decoder) <= 128u * 1024u,
              "Decoder must stay within the 128 KiB memory budget");

enum class EncodeError : std::uint8_t {
  None = 0,
  InvalidFixedLength,
  TooLarge,
  OutputTooSmall,
};

struct EncodeStatus {
  EncodeError error = EncodeError::None;
  std::size_t required = 0;
  std::size_t written = 0;

  [[nodiscard]] explicit operator bool() const noexcept {
    return error == EncodeError::None;
  }
};

struct EncodeRequest {
  std::uint16_t channel_id = 0;
  std::uint8_t data_version = 0;
  std::uint8_t sequence_number = 0;
  std::uint8_t data_type = 0;
  std::uint64_t relative_time = 0;  // 48-bit

  bool secondary_header = false;
  bool secondary_time_source = false;
  bool rtc_sync_error = false;
  bool data_overflow = false;
  std::uint8_t secondary_time_format = 0;  // flags bits 3..2
  std::uint64_t secondary_time = 0;
  DataChecksumKind data_checksum_kind = DataChecksumKind::None;

  std::span<const std::uint8_t> data;

  // 0 = smallest 4-byte-aligned packet.  Otherwise the exact packet length.
  std::uint32_t fixed_packet_length = 0;
  std::uint8_t filler_byte = 0x00;
};

class Encoder {
 public:
  [[nodiscard]] static std::size_t encoded_size(
      const EncodeRequest& request) noexcept {
    const std::uint64_t body =
        static_cast<std::uint64_t>(kPrimaryHeaderSize) +
        (request.secondary_header ? kSecondaryHeaderSize : 0u) +
        request.data.size() +
        data_checksum_size(request.data_checksum_kind);
    std::uint64_t total = 0;
    if (request.fixed_packet_length != 0) {
      if (request.fixed_packet_length < body ||
          (request.fixed_packet_length & 3u) != 0) {
        return 0;
      }
      total = request.fixed_packet_length;
    } else {
      total = (body + 3u) & ~std::uint64_t{3u};
    }
    if (total > std::numeric_limits<std::uint32_t>::max()) {
      return 0;
    }
    return static_cast<std::size_t>(total);
  }

  [[nodiscard]] static EncodeStatus encode_to(
      const EncodeRequest& request, std::span<std::uint8_t> output) noexcept {
    const std::size_t required = encoded_size(request);
    if (required == 0) {
      return EncodeStatus{EncodeError::InvalidFixedLength, 0, 0};
    }
    if (output.size() < required) {
      return EncodeStatus{EncodeError::OutputTooSmall, required, 0};
    }

    const bool secondary = request.secondary_header;
    const std::size_t secondary_bytes =
        secondary ? kSecondaryHeaderSize : 0u;
    const std::size_t checksum_bytes =
        data_checksum_size(request.data_checksum_kind);
    const std::size_t body_offset = kPrimaryHeaderSize + secondary_bytes;
    const std::size_t filler_length =
        required - body_offset - request.data.size() - checksum_bytes;

    std::uint8_t flags = static_cast<std::uint8_t>(
        secondary ? 0x80u : 0u);
    if (secondary && request.secondary_time_source) {
      flags |= 0x40u;
    }
    if (request.rtc_sync_error) {
      flags |= 0x20u;
    }
    if (request.data_overflow) {
      flags |= 0x10u;
    }
    flags |= static_cast<std::uint8_t>(
        (request.secondary_time_format & 0x03u) << 2u);
    flags |= static_cast<std::uint8_t>(request.data_checksum_kind);

    detail::store_be16(output.data(), kSyncPattern);
    detail::store_be16(output.data() + 2, request.channel_id);
    detail::store_be32(output.data() + 4,
                       static_cast<std::uint32_t>(required));
    detail::store_be32(output.data() + 8,
                       static_cast<std::uint32_t>(request.data.size()));
    output[12] = request.data_version;
    output[13] = request.sequence_number;
    output[14] = flags;
    output[15] = request.data_type;
    detail::store_be48(output.data() + 16, request.relative_time);
    detail::store_be16(
        output.data() + 22,
        detail::sum_be16(output.data(), kPrimaryHeaderSize - 2u));

    if (secondary) {
      detail::store_be32(output.data() + kPrimaryHeaderSize,
                         static_cast<std::uint32_t>(request.secondary_time >>
                                                    32u));
      detail::store_be32(output.data() + kPrimaryHeaderSize + 4,
                         static_cast<std::uint32_t>(request.secondary_time));
      detail::store_be16(output.data() + kPrimaryHeaderSize + 8, 0);
      detail::store_be16(
          output.data() + kPrimaryHeaderSize + kSecondaryHeaderSize - 2,
          detail::sum_be16(output.data() + kPrimaryHeaderSize,
                           kSecondaryHeaderSize - 2u));
    }

    if (!request.data.empty()) {
      std::memcpy(output.data() + body_offset, request.data.data(),
                  request.data.size());
    }
    if (filler_length != 0) {
      std::memset(output.data() + body_offset + request.data.size(),
                  request.filler_byte, filler_length);
    }

    if (checksum_bytes != 0) {
      const std::uint32_t sum = data_checksum(
          std::span<const std::uint8_t>(
              output.data() + body_offset,
              request.data.size() + filler_length),
          request.data_checksum_kind);
      std::uint8_t* trailer = output.data() + required - checksum_bytes;
      if (checksum_bytes == 1) {
        trailer[0] = static_cast<std::uint8_t>(sum);
      } else if (checksum_bytes == 2) {
        detail::store_be16(trailer, static_cast<std::uint16_t>(sum));
      } else {
        detail::store_be32(trailer, sum);
      }
    }

    return EncodeStatus{EncodeError::None, required, required};
  }

  [[nodiscard]] static std::vector<std::uint8_t> encode(
      const EncodeRequest& request) {
    const std::size_t required = encoded_size(request);
    if (required == 0) {
      throw std::invalid_argument("invalid Chapter 10 packet length");
    }
    std::vector<std::uint8_t> packet(required);
    const EncodeStatus status = encode_to(request, packet);
    if (!status) {
      throw std::invalid_argument("unable to encode Chapter 10 packet");
    }
    return packet;
  }
};

using StreamDecoder = Decoder;
using PacketEncoder = Encoder;

}  // namespace irig106::ch10

#endif  // IRIG106_CH10_HPP
