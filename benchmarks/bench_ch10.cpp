#include "irig106/ch10.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace ch10 = irig106::ch10;

namespace {

volatile std::uint64_t g_sink = 0;

std::vector<std::uint8_t> build_stream(std::size_t packet_count,
                                       std::size_t payload_size,
                                       ch10::DataChecksumKind checksum) {
  std::vector<std::uint8_t> payload(payload_size);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<std::uint8_t>(i * 17u + 3u);
  }

  ch10::EncodeRequest request;
  request.channel_id = 1;
  request.data_version = 0x0B;
  request.data_type = 0x09;
  request.relative_time = 0x0000'1234'5678'9ABCu;
  request.data = payload;
  request.data_checksum_kind = checksum;

  std::vector<std::uint8_t> stream;
  stream.reserve(packet_count * (payload_size + 32u));
  for (std::size_t i = 0; i < packet_count; ++i) {
    request.sequence_number = static_cast<std::uint8_t>(i);
    const auto packet = ch10::Encoder::encode(request);
    stream.insert(stream.end(), packet.begin(), packet.end());
  }
  return stream;
}

double run_once(std::span<const std::uint8_t> stream, std::uint64_t& packets,
                std::size_t chunk_size) {
  ch10::Decoder decoder;
  const auto on_packet = [&](const ch10::PacketView& view) {
    ++packets;
    g_sink += view.packet.size() + view.header.sequence_number;
  };
  const auto start = std::chrono::steady_clock::now();
  if (chunk_size == 0 || chunk_size >= stream.size()) {
    decoder.feed(stream, on_packet);
  } else {
    for (std::size_t offset = 0; offset < stream.size();
         offset += chunk_size) {
      const std::size_t size = std::min(chunk_size, stream.size() - offset);
      decoder.feed(stream.subspan(offset, size), on_packet);
    }
  }
  decoder.finish();
  const auto end = std::chrono::steady_clock::now();
  return std::chrono::duration<double>(end - start).count();
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t packet_count = 500000;
  if (argc > 1) {
    packet_count = static_cast<std::size_t>(std::strtoull(argv[1], nullptr, 10));
  }

  std::printf("decoder size: %zu bytes\n", sizeof(ch10::Decoder));
  bool all_ok = true;

  struct Case {
    const char* name;
    std::size_t payload;
    ch10::DataChecksumKind checksum;
    std::size_t chunk;
  };
  const Case cases[] = {
      {"whole/32B/no checksum", 32, ch10::DataChecksumKind::None, 0},
      {"whole/64B/16-bit", 64, ch10::DataChecksumKind::Bits16, 0},
      {"byte-wise/32B/no checksum", 32, ch10::DataChecksumKind::None, 1},
      {"4KiB chunks/64B/32-bit", 64, ch10::DataChecksumKind::Bits32, 4096},
  };

  for (const auto& test : cases) {
    const auto stream =
        build_stream(packet_count, test.payload, test.checksum);
    std::uint64_t packets = 0;
    run_once(stream, packets, test.chunk);  // warm-up
    packets = 0;
    const double seconds = run_once(stream, packets, test.chunk);
    const double pps = static_cast<double>(packets) / seconds;
    std::printf("%-32s %10.0f packets/s  (%llu packets, %.3f s)\n", test.name,
                pps, static_cast<unsigned long long>(packets), seconds);
    if (packets != packet_count) {
      all_ok = false;
    }
    if (test.chunk == 0 && pps < 350000.0) {
      all_ok = false;
    }
  }

  if (g_sink == 0) {
    all_ok = false;
  }
  return all_ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
