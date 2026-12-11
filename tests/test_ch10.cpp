#include "irig106/ch10.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace ch10 = irig106::ch10;

namespace {

int g_failures = 0;

#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                         \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__,   \
                   #condition);                                                 \
      ++g_failures;                                                             \
    }                                                                           \
  } while (false)

struct DecodedPacket {
  std::uint16_t channel_id = 0;
  std::uint8_t sequence = 0;
  std::uint8_t flags = 0;
  std::uint32_t packet_length = 0;
  std::uint32_t data_length = 0;
  std::vector<std::uint8_t> data;
  std::vector<std::uint8_t> filler;
  std::vector<std::uint8_t> secondary;
  std::uint64_t offset = 0;
  bool continuous = true;
  std::uint8_t gap = 0;
};

struct RunResult {
  std::vector<DecodedPacket> packets;
  std::vector<ch10::DecodeError> errors;
  ch10::DecodeStats stats;
  ch10::FeedResult finish;
};

DecodedPacket snapshot(const ch10::PacketView& view) {
  DecodedPacket packet;
  packet.channel_id = view.header.channel_id;
  packet.sequence = view.header.sequence_number;
  packet.flags = view.header.packet_flags;
  packet.packet_length = view.header.packet_length;
  packet.data_length = view.header.data_length;
  packet.data.assign(view.data.begin(), view.data.end());
  packet.filler.assign(view.filler.begin(), view.filler.end());
  packet.secondary.assign(view.secondary_header.begin(),
                          view.secondary_header.end());
  packet.offset = view.stream_offset;
  packet.continuous = view.sequence_continuous;
  packet.gap = view.sequence_gap;
  return packet;
}

template <class Feed>
RunResult decode_with(Feed&& feed) {
  ch10::Decoder decoder;
  RunResult result;
  const auto on_packet = [&](const ch10::PacketView& view) {
    result.packets.push_back(snapshot(view));
  };
  const auto on_error = [&](const ch10::DecodeError& error) {
    result.errors.push_back(error);
  };
  feed(decoder, on_packet, on_error);
  result.finish = decoder.finish(on_error);
  result.stats = decoder.stats();
  return result;
}

RunResult decode_whole(std::span<const std::uint8_t> input,
                       ch10::DecoderOptions options = {}) {
  ch10::Decoder decoder(options);
  RunResult result;
  const auto on_packet = [&](const ch10::PacketView& view) {
    result.packets.push_back(snapshot(view));
  };
  const auto on_error = [&](const ch10::DecodeError& error) {
    result.errors.push_back(error);
  };
  decoder.feed(input, on_packet, on_error);
  result.finish = decoder.finish(on_error);
  result.stats = decoder.stats();
  return result;
}

RunResult decode_fixed_chunks(std::span<const std::uint8_t> input,
                              std::size_t chunk,
                              ch10::DecoderOptions options = {}) {
  ch10::Decoder decoder(options);
  RunResult result;
  const auto on_packet = [&](const ch10::PacketView& view) {
    result.packets.push_back(snapshot(view));
  };
  const auto on_error = [&](const ch10::DecodeError& error) {
    result.errors.push_back(error);
  };
  for (std::size_t offset = 0; offset < input.size(); offset += chunk) {
    const std::size_t size = std::min(chunk, input.size() - offset);
    decoder.feed(input.subspan(offset, size), on_packet, on_error);
  }
  result.finish = decoder.finish(on_error);
  result.stats = decoder.stats();
  return result;
}

RunResult decode_random_chunks(std::span<const std::uint8_t> input,
                               std::uint32_t seed,
                               ch10::DecoderOptions options = {}) {
  ch10::Decoder decoder(options);
  RunResult result;
  std::mt19937 rng(seed);
  std::uniform_int_distribution<std::size_t> size_dist(1, 97);
  const auto on_packet = [&](const ch10::PacketView& view) {
    result.packets.push_back(snapshot(view));
  };
  const auto on_error = [&](const ch10::DecodeError& error) {
    result.errors.push_back(error);
  };
  std::size_t offset = 0;
  while (offset < input.size()) {
    const std::size_t size =
        std::min(size_dist(rng), input.size() - offset);
    decoder.feed(input.subspan(offset, size), on_packet, on_error);
    offset += size;
  }
  result.finish = decoder.finish(on_error);
  result.stats = decoder.stats();
  return result;
}

bool same_run(const RunResult& lhs, const RunResult& rhs) {
  if (lhs.packets.size() != rhs.packets.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhs.packets.size(); ++i) {
    const auto& a = lhs.packets[i];
    const auto& b = rhs.packets[i];
    if (a.channel_id != b.channel_id || a.sequence != b.sequence ||
        a.flags != b.flags || a.packet_length != b.packet_length ||
        a.data_length != b.data_length || a.offset != b.offset ||
        a.data != b.data || a.filler != b.filler ||
        a.secondary != b.secondary) {
      return false;
    }
  }
  if (lhs.errors.size() != rhs.errors.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhs.errors.size(); ++i) {
    const auto& a = lhs.errors[i];
    const auto& b = rhs.errors[i];
    if (a.code != b.code || a.stream_offset != b.stream_offset ||
        a.packet_length != b.packet_length ||
        a.available_bytes != b.available_bytes) {
      return false;
    }
  }
  return lhs.stats.packets_decoded == rhs.stats.packets_decoded &&
         lhs.stats.packets_rejected == rhs.stats.packets_rejected &&
         lhs.stats.errors_reported == rhs.stats.errors_reported &&
         lhs.stats.sync_bytes_skipped == rhs.stats.sync_bytes_skipped &&
         lhs.stats.truncated_bytes == rhs.stats.truncated_bytes &&
         lhs.stats.sequence_discontinuities ==
             rhs.stats.sequence_discontinuities &&
         lhs.stats.sequence_packets_lost == rhs.stats.sequence_packets_lost;
}

std::vector<std::uint8_t> make_packet(
    std::uint16_t channel, std::uint8_t sequence,
    std::span<const std::uint8_t> payload,
    ch10::DataChecksumKind checksum = ch10::DataChecksumKind::None,
    bool secondary = false, std::uint8_t data_type = 0x09,
    std::uint32_t fixed_length = 0, std::uint8_t filler = 0x00) {
  ch10::EncodeRequest request;
  request.channel_id = channel;
  request.data_version = 0x0B;
  request.sequence_number = sequence;
  request.data_type = data_type;
  request.relative_time = 0x0000'1234'5678'9ABCu & 0xFFFF'FFFF'FFFFull;
  request.secondary_header = secondary;
  request.secondary_time = 0x1122'3344'5566'7788ull;
  request.data_checksum_kind = checksum;
  request.data = payload;
  request.fixed_packet_length = fixed_length;
  request.filler_byte = filler;
  return ch10::Encoder::encode(request);
}

void store_be16(std::vector<std::uint8_t>& bytes, std::size_t offset,
                std::uint16_t value) {
  bytes[offset] = static_cast<std::uint8_t>(value >> 8u);
  bytes[offset + 1] = static_cast<std::uint8_t>(value);
}

void store_be32(std::vector<std::uint8_t>& bytes, std::size_t offset,
                std::uint32_t value) {
  bytes[offset] = static_cast<std::uint8_t>(value >> 24u);
  bytes[offset + 1] = static_cast<std::uint8_t>(value >> 16u);
  bytes[offset + 2] = static_cast<std::uint8_t>(value >> 8u);
  bytes[offset + 3] = static_cast<std::uint8_t>(value);
}

void refresh_header_checksum(std::vector<std::uint8_t>& packet) {
  const std::uint16_t sum = ch10::header_checksum(
      std::span<const std::uint8_t>(packet.data(), ch10::kPrimaryHeaderSize));
  store_be16(packet, 22, sum);
}

std::vector<std::uint8_t> bytes(std::initializer_list<std::uint8_t> values) {
  return std::vector<std::uint8_t>(values);
}

void test_checksum_vectors() {
  CHECK(ch10::detail::load_be16(bytes({0x12, 0x34}).data()) == 0x1234);
  CHECK(ch10::detail::load_be32(bytes({0x12, 0x34, 0x56, 0x78}).data()) ==
        0x12345678u);

  const auto sample = bytes({0x01, 0x02, 0x03, 0x04, 0xFF});
  CHECK(ch10::data_checksum(sample, ch10::DataChecksumKind::Bits8) == 0x09u);
  CHECK(ch10::data_checksum(sample, ch10::DataChecksumKind::Bits16) ==
        0x0406u);
  CHECK(ch10::data_checksum(sample, ch10::DataChecksumKind::Bits32) ==
        0x01020304u);
}

void test_roundtrip_and_layout() {
  for (const auto kind :
       {ch10::DataChecksumKind::None, ch10::DataChecksumKind::Bits8,
        ch10::DataChecksumKind::Bits16, ch10::DataChecksumKind::Bits32}) {
    for (const bool secondary : {false, true}) {
      for (const std::size_t data_size : {std::size_t{0}, std::size_t{1},
                                          std::size_t{7}, std::size_t{64},
                                          std::size_t{1021}}) {
        std::vector<std::uint8_t> payload(data_size);
        for (std::size_t i = 0; i < payload.size(); ++i) {
          payload[i] = static_cast<std::uint8_t>(i * 31u + 7u);
        }
        const auto packet =
            make_packet(0x1234u, 42, payload, kind, secondary);
        const auto result = decode_whole(packet);
        CHECK(result.packets.size() == 1);
        CHECK(result.errors.empty());
        if (result.packets.empty()) {
          continue;
        }
        const auto& decoded = result.packets[0];
        CHECK(decoded.channel_id == 0x1234u);
        CHECK(decoded.sequence == 42);
        CHECK(decoded.data == payload);
        CHECK(decoded.packet_length == packet.size());
        CHECK(decoded.data_length == payload.size());
        CHECK(decoded.secondary.size() ==
              (secondary ? ch10::kSecondaryHeaderSize : 0u));
        CHECK(decoded.filler.size() <= 3u);
        CHECK(result.stats.packets_decoded == 1);
        CHECK(result.stats.packets_rejected == 0);
        CHECK(result.stats.header_checksum_errors == 0);
        CHECK(result.stats.data_checksum_errors == 0);
      }
    }
  }

  const auto payload = bytes({1, 2, 3, 4, 5});
  const auto packet =
      make_packet(1, 1, payload, ch10::DataChecksumKind::Bits16, true);
  CHECK(packet.size() % 4u == 0u);
  const auto result = decode_whole(packet);
  CHECK(result.packets.size() == 1);
  CHECK(result.packets[0].data == payload);
  CHECK(result.packets[0].secondary.size() == ch10::kSecondaryHeaderSize);
}

void test_malformed_packets_are_rejected() {
  const auto payload = bytes({0x10, 0x20, 0x30, 0x40, 0x50, 0x60});
  const auto good =
      make_packet(7, 3, payload, ch10::DataChecksumKind::Bits32, true);

  {
    auto bad_sync = good;
    bad_sync[0] = 0x00;
    const auto result = decode_whole(bad_sync);
    CHECK(result.packets.empty());
    CHECK(result.errors.empty());  // it is indistinguishable from garbage
  }

  {
    auto bad = good;
    store_be32(bad, 4, 0);
    refresh_header_checksum(bad);
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code == ch10::ErrorCode::InvalidPacketLength);
  }

  {
    auto bad = good;
    store_be32(bad, 4, 25);
    refresh_header_checksum(bad);
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code ==
          ch10::ErrorCode::MisalignedPacketLength);
  }

  {
    auto bad = good;
    store_be32(bad, 4, 200000);
    refresh_header_checksum(bad);
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code == ch10::ErrorCode::PacketTooLarge);
  }

  {
    auto bad = good;
    store_be32(bad, 8, 1000);
    refresh_header_checksum(bad);
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code == ch10::ErrorCode::InvalidDataLength);
  }

  {
    auto bad = good;
    bad[22] ^= 0x5Au;
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code ==
          ch10::ErrorCode::HeaderChecksumMismatch);
    CHECK(result.stats.header_checksum_errors == 1);
  }

  {
    auto bad = good;
    bad[34] ^= 0xFFu;  // secondary header checksum
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code ==
          ch10::ErrorCode::SecondaryHeaderChecksumMismatch);
    CHECK(result.stats.secondary_checksum_errors == 1);
  }

  {
    auto bad = good;
    bad[36] ^= 0xFFu;  // first data byte
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code == ch10::ErrorCode::DataChecksumMismatch);
    CHECK(result.stats.data_checksum_errors == 1);
  }

  {
    auto bad = good;
    bad[14] = static_cast<std::uint8_t>(bad[14] & ~0x80u);  // no secondary
    refresh_header_checksum(bad);
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code == ch10::ErrorCode::InvalidFillerLength);
  }

  {
    auto bad = good;
    bad[14] = static_cast<std::uint8_t>(bad[14] & ~0x80u);
    bad[14] |= 0x40u;  // secondary time source without secondary header
    refresh_header_checksum(bad);
    const auto result = decode_whole(bad);
    CHECK(result.packets.empty());
    CHECK(!result.errors.empty());
    CHECK(result.errors[0].code == ch10::ErrorCode::InvalidPacketFlags);
  }

  {
    const auto extended_filler =
        make_packet(9, 1, payload, ch10::DataChecksumKind::None, false, 0x09,
                    64);
    CHECK(extended_filler.size() == 64);
    const auto strict = decode_whole(extended_filler);
    CHECK(strict.packets.empty());
    CHECK(!strict.errors.empty());
    CHECK(strict.errors[0].code == ch10::ErrorCode::InvalidFillerLength);

    ch10::DecoderOptions relaxed;
    relaxed.allow_extended_filler = true;
    const auto accepted = decode_whole(extended_filler, relaxed);
    CHECK(accepted.packets.size() == 1);
    CHECK(accepted.errors.empty());
    CHECK(accepted.packets[0].filler.size() == 64 - 24 - payload.size());
  }

  {
    const auto bad_filler =
        make_packet(9, 2, payload, ch10::DataChecksumKind::None, false, 0x09,
                    0, 0x7Fu);
    const auto first = decode_whole(bad_filler);
    CHECK(first.packets.size() == 1);  // value checking is opt-in

    ch10::DecoderOptions strict;
    strict.validate_filler_bytes = true;
    const auto second = decode_whole(bad_filler, strict);
    CHECK(second.packets.empty());
    CHECK(!second.errors.empty());
    CHECK(second.errors[0].code == ch10::ErrorCode::InvalidFillerByte);
  }
}

void test_resynchronisation() {
  const auto p1 =
      make_packet(1, 1, bytes({1, 2, 3}), ch10::DataChecksumKind::Bits8);
  const auto p2 =
      make_packet(2, 7, bytes({9, 8, 7, 6}), ch10::DataChecksumKind::Bits16,
                  true);
  const auto garbage = bytes({0x00, 0xEB, 0x00, 0x11, 0xEB, 0xEB, 0x25, 0x55,
                              0x25, 0xEB, 0x22, 0xEB, 0x25, 0x00});

  std::vector<std::uint8_t> stream;
  stream.insert(stream.end(), garbage.begin(), garbage.end());
  stream.insert(stream.end(), p1.begin(), p1.end());
  stream.insert(stream.end(), garbage.begin(), garbage.end());
  stream.insert(stream.end(), p2.begin(), p2.end());
  stream.insert(stream.end(), garbage.begin(), garbage.end());

  const auto whole = decode_whole(stream);
  CHECK(whole.packets.size() == 2);
  CHECK(whole.packets[0].channel_id == 1);
  CHECK(whole.packets[1].channel_id == 2);
  // The deliberately embedded "EB EB 25" run may be probed as a false
  // candidate before the scanner reaches the real packet.

  const auto bytewise = decode_fixed_chunks(stream, 1);
  CHECK(same_run(whole, bytewise));

  auto bad_header = make_packet(3, 1, bytes({4, 5, 6}));
  bad_header[13] ^= 0x01u;
  std::vector<std::uint8_t> mixed;
  mixed.insert(mixed.end(), bad_header.begin(), bad_header.end());
  mixed.insert(mixed.end(), p1.begin(), p1.end());
  const auto result = decode_whole(mixed);
  CHECK(result.packets.size() == 1);
  CHECK(result.packets[0].channel_id == 1);
  CHECK(!result.errors.empty());
  CHECK(result.errors[0].code ==
        ch10::ErrorCode::HeaderChecksumMismatch);

  // A false sync with a plausible but much larger declared length must be
  // rejected from its header alone.  It must not delay or consume the valid
  // packet that follows.
  {
    auto false_candidate =
        make_packet(4, 0, bytes({1, 2, 3, 4}));
    store_be32(false_candidate, 4, 100);
    refresh_header_checksum(false_candidate);
    std::vector<std::uint8_t> stream_with_false_sync;
    stream_with_false_sync.insert(stream_with_false_sync.end(),
                                  false_candidate.begin(),
                                  false_candidate.end());
    stream_with_false_sync.insert(stream_with_false_sync.end(), p1.begin(),
                                  p1.end());
    const auto recovered = decode_whole(stream_with_false_sync);
    CHECK(recovered.packets.size() == 1);
    CHECK(recovered.packets[0].channel_id == 1);
  }

  {
    auto false_candidate =
        make_packet(4, 0, bytes({1, 2, 3, 4}));
    store_be32(false_candidate, 4, 100);
    // Deliberately leave the old header checksum in place.
    std::vector<std::uint8_t> stream_with_false_sync;
    stream_with_false_sync.insert(stream_with_false_sync.end(),
                                  false_candidate.begin(),
                                  false_candidate.end());
    stream_with_false_sync.insert(stream_with_false_sync.end(), p1.begin(),
                                  p1.end());
    const auto recovered = decode_whole(stream_with_false_sync);
    CHECK(recovered.packets.size() == 1);
    CHECK(recovered.packets[0].channel_id == 1);
  }
}

void test_every_truncation_prefix() {
  const auto payload = bytes({0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x11});
  const auto packet =
      make_packet(5, 9, payload, ch10::DataChecksumKind::Bits32, true);
  CHECK(packet.size() > ch10::kPrimaryHeaderSize + ch10::kSecondaryHeaderSize);

  for (std::size_t prefix = 0; prefix < packet.size(); ++prefix) {
    ch10::Decoder decoder;
    int packets = 0;
    std::vector<ch10::DecodeError> errors;
    const auto on_packet = [&](const ch10::PacketView&) { ++packets; };
    const auto on_error = [&](const ch10::DecodeError& error) {
      errors.push_back(error);
    };
    decoder.feed(std::span<const std::uint8_t>(packet.data(), prefix),
                 on_packet, on_error);
    const auto finish = decoder.finish(on_error);
    CHECK(packets == 0);
    CHECK(decoder.stats().packets_decoded == 0);
    if (prefix == 0) {
      CHECK(errors.empty());
      CHECK(finish.errors == 0);
    } else {
      CHECK(errors.size() == 1);
      CHECK(finish.errors == 1);
      CHECK(errors[0].code == ch10::ErrorCode::TruncatedPacket);
      CHECK(errors[0].available_bytes == prefix);
      CHECK(decoder.stats().truncated_bytes == prefix);
    }
  }
}

void test_fragmentation_equivalence() {
  std::vector<std::uint8_t> stream;
  const auto append = [&](const std::vector<std::uint8_t>& bytes) {
    stream.insert(stream.end(), bytes.begin(), bytes.end());
  };

  append(bytes({0x00, 0xEB, 0x00, 0xEB, 0xEB, 0x25}));
  append(make_packet(10, 0, bytes({1, 2, 3}),
                     ch10::DataChecksumKind::Bits8));
  append(make_packet(10, 1, bytes({4, 5, 6, 7, 8}),
                     ch10::DataChecksumKind::Bits16, true));
  auto bad_data = make_packet(11, 0, bytes({0xDE, 0xAD, 0xBE, 0xEF}),
                              ch10::DataChecksumKind::Bits32);
  bad_data[24] ^= 0x01u;
  append(bad_data);
  append(make_packet(10, 2, bytes({9, 10, 11, 12, 13, 14}),
                     ch10::DataChecksumKind::Bits32));
  auto bad_structure = make_packet(13, 0, bytes({1, 2, 3, 4}));
  store_be32(bad_structure, 8, 100);
  refresh_header_checksum(bad_structure);
  append(bad_structure);
  append(bytes({0xEB, 0x25, 0x00, 0x01, 0x00}));
  append(make_packet(12, 200, bytes({21, 22, 23, 24, 25}),
                     ch10::DataChecksumKind::None, true, 0x19));
  append(bytes({0xEB, 0x00, 0x25, 0x13, 0x00, 0x00, 0x00, 0x18}));
  append(make_packet(12, 201, bytes({31, 32, 33}),
                     ch10::DataChecksumKind::Bits8));
  // Deliberately leave a truncated tail.
  const auto tail =
      make_packet(12, 202, bytes({41, 42, 43, 44, 45, 46, 47}),
                  ch10::DataChecksumKind::Bits16, true);
  stream.insert(stream.end(), tail.begin(), tail.begin() + 30);

  const auto whole = decode_whole(stream);
  CHECK(whole.packets.size() == 5);
  CHECK(!whole.errors.empty());
  CHECK(whole.errors.back().code == ch10::ErrorCode::TruncatedPacket);

  for (const std::size_t chunk : {std::size_t{1}, std::size_t{2},
                                  std::size_t{3}, std::size_t{5},
                                  std::size_t{7}, std::size_t{13},
                                  std::size_t{64}, std::size_t{1024},
                                  std::size_t{65536}}) {
    const auto fragmented = decode_fixed_chunks(stream, chunk);
    if (!same_run(whole, fragmented)) {
      std::fprintf(stderr, "fragmentation mismatch at chunk=%zu\n", chunk);
      CHECK(false);
    }
  }

  for (std::uint32_t seed = 0; seed < 25; ++seed) {
    const auto fragmented = decode_random_chunks(stream, seed);
    if (!same_run(whole, fragmented)) {
      std::fprintf(stderr, "random fragmentation mismatch seed=%u\n", seed);
      CHECK(false);
    }
  }
}

void test_sequence_tracking() {
  std::vector<std::uint8_t> stream;
  for (const std::uint8_t sequence :
       {std::uint8_t{0}, std::uint8_t{1}, std::uint8_t{2}, std::uint8_t{5},
        std::uint8_t{255}, std::uint8_t{0}}) {
    const auto packet = make_packet(77, sequence, bytes({sequence}));
    stream.insert(stream.end(), packet.begin(), packet.end());
  }
  for (const std::uint8_t sequence :
       {std::uint8_t{10}, std::uint8_t{11}}) {
    const auto packet = make_packet(88, sequence, bytes({sequence}));
    stream.insert(stream.end(), packet.begin(), packet.end());
  }

  const auto result = decode_whole(stream);
  CHECK(result.packets.size() == 8);
  CHECK(result.stats.sequence_discontinuities == 2);
  CHECK(result.stats.sequence_packets_lost == 2);
  CHECK(result.packets[3].continuous == false);
  CHECK(result.packets[3].gap == 2);
  CHECK(result.packets[4].continuous == false);
  CHECK(result.packets[5].continuous == true);  // 0 after 255 is continuous
  CHECK(result.packets[5].gap == 0);
  CHECK(result.packets[6].continuous == true);   // other channel is independent
}

void test_encoder_to_buffer() {
  const auto payload = bytes({1, 2, 3, 4, 5, 6});
  ch10::EncodeRequest request;
  request.channel_id = 2;
  request.sequence_number = 3;
  request.data = payload;
  request.data_checksum_kind = ch10::DataChecksumKind::Bits16;
  request.secondary_header = true;
  request.secondary_time_source = true;

  const std::size_t required = ch10::Encoder::encoded_size(request);
  CHECK(required != 0);
  CHECK(required % 4u == 0u);

  std::array<std::uint8_t, 4> too_small{};
  const auto small = ch10::Encoder::encode_to(request, too_small);
  CHECK(!small);
  CHECK(small.error == ch10::EncodeError::OutputTooSmall);
  CHECK(small.required == required);

  std::vector<std::uint8_t> output(required);
  const auto exact = ch10::Encoder::encode_to(request, output);
  CHECK(static_cast<bool>(exact));
  CHECK(exact.written == required);
  const auto result = decode_whole(output);
  CHECK(result.packets.size() == 1);
  CHECK(result.packets[0].data == payload);
  CHECK(result.packets[0].secondary.size() == ch10::kSecondaryHeaderSize);

  request.fixed_packet_length = 37;
  CHECK(ch10::Encoder::encoded_size(request) == 0);
  request.fixed_packet_length = static_cast<std::uint32_t>(required + 3);
  CHECK(ch10::Encoder::encoded_size(request) == 0);
  request.fixed_packet_length = static_cast<std::uint32_t>(required + 4);
  CHECK(ch10::Encoder::encoded_size(request) == required + 4);
}

void test_decoder_buffer_boundary() {
  constexpr std::size_t kChecksumBytes = 4;
  const std::size_t max_payload =
      ch10::kDecoderBufferCapacity - ch10::kPrimaryHeaderSize - kChecksumBytes;
  std::vector<std::uint8_t> payload(max_payload);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<std::uint8_t>(i * 13u + 1u);
  }
  const auto packet = make_packet(3, 1, payload,
                                  ch10::DataChecksumKind::Bits32);
  CHECK(packet.size() == ch10::kDecoderBufferCapacity);

  const auto whole = decode_whole(packet);
  CHECK(whole.packets.size() == 1);
  CHECK(whole.errors.empty());
  CHECK(whole.packets[0].data == payload);

  const auto fragmented = decode_fixed_chunks(packet, 4096);
  CHECK(same_run(whole, fragmented));

  std::vector<std::uint8_t> too_large = packet;
  too_large.insert(too_large.end(), {0, 0, 0, 0});
  store_be32(too_large, 4,
             static_cast<std::uint32_t>(ch10::kDecoderBufferCapacity + 4));
  refresh_header_checksum(too_large);
  const auto rejected = decode_whole(too_large);
  CHECK(rejected.packets.empty());
  CHECK(!rejected.errors.empty());
  CHECK(rejected.errors[0].code == ch10::ErrorCode::PacketTooLarge);
}

void test_large_stream_chunk_equivalence() {
  std::vector<std::uint8_t> payload(64);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<std::uint8_t>(i * 7u + 5u);
  }
  std::vector<std::uint8_t> stream;
  stream.reserve(3000 * 96);
  std::array<std::uint8_t, 5> next_sequence{};
  for (int i = 0; i < 3000; ++i) {
    const auto channel = static_cast<std::uint16_t>(i % 5);
    const std::uint8_t sequence = next_sequence[channel]++;
    const auto packet = make_packet(
        channel, sequence, payload,
        (i % 3) == 0 ? ch10::DataChecksumKind::Bits32
                     : ch10::DataChecksumKind::Bits16,
        (i % 7) == 0);
    stream.insert(stream.end(), packet.begin(), packet.end());
  }
  CHECK(stream.size() > ch10::kDecoderBufferCapacity);

  const auto whole = decode_whole(stream);
  CHECK(whole.packets.size() == 3000);
  CHECK(whole.errors.empty());
  CHECK(whole.stats.sequence_discontinuities == 0);

  for (const std::size_t chunk : {std::size_t{1}, std::size_t{31},
                                  std::size_t{4096},
                                  std::size_t{ch10::kDecoderBufferCapacity}}) {
    const auto fragmented = decode_fixed_chunks(stream, chunk);
    if (!same_run(whole, fragmented)) {
      std::fprintf(stderr, "large stream mismatch at chunk=%zu\n", chunk);
      CHECK(false);
    }
  }
}

void test_random_fuzz_no_crash() {
  std::mt19937 rng(0xC0FFEEu);
  std::uniform_int_distribution<std::size_t> length_dist(0, 4096);
  std::uniform_int_distribution<int> byte_dist(0, 255);
  std::uniform_int_distribution<std::size_t> chunk_dist(1, 211);

  for (int iteration = 0; iteration < 600; ++iteration) {
    std::vector<std::uint8_t> data(length_dist(rng));
    for (auto& byte : data) {
      byte = static_cast<std::uint8_t>(byte_dist(rng));
    }
    if ((iteration % 3) == 0 && data.size() >= 2) {
      data[0] = 0xEBu;
      data[1] = 0x25u;
    }

    ch10::Decoder decoder;
    const auto on_packet = [](const ch10::PacketView& view) {
      volatile std::size_t size = view.packet.size();
      (void)size;
    };
    std::size_t offset = 0;
    while (offset < data.size()) {
      const std::size_t size = std::min(chunk_dist(rng), data.size() - offset);
      decoder.feed(std::span<const std::uint8_t>(data.data() + offset, size),
                   on_packet);
      offset += size;
    }
    decoder.finish();
  }
}

void test_multithreaded_decoders() {
  const auto payload = bytes({1, 2, 3, 4, 5, 6, 7, 8, 9});
  std::vector<std::uint8_t> stream;
  for (int i = 0; i < 200; ++i) {
    const auto packet =
        make_packet(static_cast<std::uint16_t>(i % 7),
                    static_cast<std::uint8_t>(i), payload,
                    static_cast<ch10::DataChecksumKind>(i % 4), (i % 2) != 0);
    stream.insert(stream.end(), packet.begin(), packet.end());
  }

  const auto reference = decode_whole(stream);
  CHECK(reference.packets.size() == 200);
  CHECK(reference.errors.empty());

  std::atomic<int> mismatches{0};
  std::vector<std::thread> threads;
  for (int thread_index = 0; thread_index < 8; ++thread_index) {
    threads.emplace_back([&, thread_index] {
      for (int iteration = 0; iteration < 40; ++iteration) {
        const auto result =
            (iteration % 2) == 0
                ? decode_fixed_chunks(stream, 1 + thread_index)
                : decode_random_chunks(stream,
                                       static_cast<std::uint32_t>(
                                           thread_index * 1000 + iteration));
        if (!same_run(reference, result)) {
          ++mismatches;
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  CHECK(mismatches.load() == 0);
}

}  // namespace

int main() {
  static_assert(sizeof(ch10::Decoder) <= 128u * 1024u);
  std::printf("sizeof(Decoder) = %zu bytes\n", sizeof(ch10::Decoder));

  test_checksum_vectors();
  test_roundtrip_and_layout();
  test_malformed_packets_are_rejected();
  test_resynchronisation();
  test_every_truncation_prefix();
  test_fragmentation_equivalence();
  test_sequence_tracking();
  test_encoder_to_buffer();
  test_decoder_buffer_boundary();
  test_large_stream_chunk_equivalence();
  test_random_fuzz_no_crash();
  test_multithreaded_decoders();

  if (g_failures != 0) {
    std::fprintf(stderr, "%d test check(s) failed\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("all Chapter 10 codec tests passed\n");
  return EXIT_SUCCESS;
}
