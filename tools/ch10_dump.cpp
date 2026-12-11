#include "irig106/ch10.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace ch10 = irig106::ch10;

int main(int argc, char** argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s <chapter10-stream>\n", argv[0]);
    return EXIT_FAILURE;
  }

  std::FILE* file = std::fopen(argv[1], "rb");
  if (file == nullptr) {
    std::perror(argv[1]);
    return EXIT_FAILURE;
  }

  ch10::Decoder decoder;
  std::array<std::uint8_t, 65536> buffer{};
  std::uint64_t packet_count = 0;
  std::uint64_t error_count = 0;

  const auto on_packet = [&](const ch10::PacketView& view) {
    ++packet_count;
    std::printf(
        "packet=%llu offset=%llu channel=%u seq=%u type=0x%02X "
        "length=%u data=%u flags=0x%02X rtc=0x%012llX\n",
        static_cast<unsigned long long>(packet_count),
        static_cast<unsigned long long>(view.stream_offset),
        view.header.channel_id, view.header.sequence_number,
        view.header.data_type, view.header.packet_length,
        view.header.data_length, view.header.packet_flags,
        static_cast<unsigned long long>(view.header.relative_time));
  };
  const auto on_error = [&](const ch10::DecodeError& error) {
    ++error_count;
    std::fprintf(stderr,
                 "error=%s offset=%llu length=%u data=%u channel=%u "
                 "available=%u\n",
                 ch10::to_string(error.code).data(),
                 static_cast<unsigned long long>(error.stream_offset),
                 error.packet_length, error.data_length, error.channel_id,
                 error.available_bytes);
  };

  while (true) {
    const std::size_t count = std::fread(buffer.data(), 1, buffer.size(), file);
    if (count != 0) {
      decoder.feed(std::span<const std::uint8_t>(buffer.data(), count),
                   on_packet, on_error);
    }
    if (count != buffer.size()) {
      break;
    }
  }
  decoder.finish(on_error);
  std::fclose(file);

  std::fprintf(stderr, "decoded=%llu errors=%llu\n",
               static_cast<unsigned long long>(packet_count),
               static_cast<unsigned long long>(error_count));
  return EXIT_SUCCESS;
}
