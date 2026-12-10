// SPDX-License-Identifier: MIT
//
// libFuzzer harness. Feeds every input through both whole-buffer and
// byte-at-a-time decoders and asserts that both follow the same state
// transitions without ever touching memory outside their buffers.

#include <cstddef>
#include <cstdint>

#include "tacacspp/tacacspp.h"

using namespace tacacspp;

namespace {

struct Summary {
  Error error = Error::Ok;
  int packets = 0;
  std::size_t consumed = 0;
};

Summary run_whole(const std::uint8_t* data, std::size_t size,
                  const Config& cfg) {
  StreamDecoder decoder(cfg);
  Summary summary;
  auto result = decoder.feed(std::span<const std::uint8_t>(data, size),
                             [&](const PacketView& p) {
                               summary.packets +=
                                   static_cast<int>(p.header.seq_no);
                             });
  summary.error = result.error;
  summary.consumed = result.bytes_consumed;
  return summary;
}

Summary run_bytewise(const std::uint8_t* data, std::size_t size,
                     const Config& cfg) {
  StreamDecoder decoder(cfg);
  Summary summary;
  for (std::size_t i = 0; i < size; ++i) {
    auto result = decoder.feed(
        std::span<const std::uint8_t>(data + i, 1),
        [&](const PacketView& p) {
          summary.packets += static_cast<int>(p.header.seq_no);
        });
    if (result.error != Error::Ok) {
      summary.error = result.error;
      summary.consumed = result.bytes_consumed;
      return summary;
    }
  }
  summary.error = decoder.last_error();
  return summary;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
  for (const std::string secret : {"", "key"}) {
    Config cfg;
    cfg.shared_secret = secret;
    cfg.max_body = 4096;
    cfg.max_sessions = 16;

    const auto whole = run_whole(data, size, cfg);
    const auto bytewise = run_bytewise(data, size, cfg);

    // The two feeding strategies must agree on error, packet count and the
    // stream offset at which processing stopped.
    if (whole.error != bytewise.error ||
        whole.packets != bytewise.packets ||
        whole.consumed != bytewise.consumed) {
      __builtin_trap();
    }
  }
  return 0;
}

#ifndef TACACSPP_LIBFUZZER
// Standalone driver used when the toolchain lacks libFuzzer. Replays any
// files passed on the command line, otherwise deterministic pseudo-random
// inputs, through exactly the same harness entry point.
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

int main(int argc, char** argv) {
  if (argc > 1) {
    for (int i = 1; i < argc; ++i) {
      std::ifstream file(argv[i], std::ios::binary);
      std::vector<std::uint8_t> input((std::istreambuf_iterator<char>(file)),
                                      std::istreambuf_iterator<char>());
      LLVMFuzzerTestOneInput(input.data(), input.size());
    }
    return 0;
  }

  std::mt19937_64 rng(0x8907);
  for (int iteration = 0; iteration < 20000; ++iteration) {
    const std::size_t size = rng() % 2048;
    std::vector<std::uint8_t> input(size);
    for (auto& octet : input) {
      octet = static_cast<std::uint8_t>(rng());
    }
    LLVMFuzzerTestOneInput(input.data(), input.size());
  }
  std::printf("standalone fuzz: 20000 inputs OK\n");
  return 0;
}
#endif
