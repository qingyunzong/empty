// SPDX-License-Identifier: MIT
//
// Single-core throughput benchmark: repeatedly decodes a pre-built stream of
// small TACACS+ authentication requests.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "tacacspp/tacacspp.h"

using namespace tacacspp;

namespace {
std::span<const std::uint8_t> bytes_of(const char* s, std::size_t n) {
  return std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(s), n);
}
}  // namespace

int main(int argc, char** argv) {
  const int iterations = argc > 1 ? std::stoi(argv[1]) : 2000;
  const int packets_per_stream = argc > 2 ? std::stoi(argv[2]) : 512;

  Config cfg;
  cfg.shared_secret = "benchmark-secret";
  cfg.role = Role::Client;
  cfg.max_sessions = static_cast<std::size_t>(packets_per_stream) * 2;

  std::vector<std::uint8_t> stream;
  for (int i = 0; i < packets_per_stream; ++i) {
    AuthRequestBody body;
    body.action = 1;
    body.priv_lvl = 1;
    body.authen_type = 1;
    body.authen_service = 1;
    static constexpr char user[] = "audit-user";
    body.user = bytes_of(user, 10);
    static constexpr char port[] = "pts/1";
    body.port = bytes_of(port, 5);
    static constexpr char addr[] = "192.0.2.7";
    body.rem_addr = bytes_of(addr, 9);
    body.data = std::span<const std::uint8_t>();
    auto packet = encode_auth_request(
        make_header(PacketType::Authentication,
                    static_cast<std::uint32_t>(i + 1), 1),
        body, cfg.shared_secret);
    stream.insert(stream.end(), packet.begin(), packet.end());
  }

  std::uint64_t total_packets = 0;
  std::uint64_t checksum = 0;
  const auto start = std::chrono::steady_clock::now();

  for (int iter = 0; iter < iterations; ++iter) {
    StreamDecoder decoder(cfg);
    auto result = decoder.feed(
        std::span<const std::uint8_t>(stream),
        [&](const PacketView& p) {
          checksum += p.header.session_id + p.user.length;
        });
    if (result.error != Error::Ok) {
      std::printf("decoder error: %s\n", to_string(result.error).data());
      return 1;
    }
    total_packets += static_cast<std::uint64_t>(packets_per_stream);
  }

  const auto stop = std::chrono::steady_clock::now();
  const double seconds =
      std::chrono::duration<double>(stop - start).count();
  const double pps = static_cast<double>(total_packets) / seconds;
  const double mbps =
      static_cast<double>(stream.size()) * iterations / seconds /
      (1024.0 * 1024.0);

  std::printf("packets=%llu  %.0f packets/s  %.1f MiB/s  checksum=%llu\n",
              static_cast<unsigned long long>(total_packets), pps, mbps,
              static_cast<unsigned long long>(checksum));
  return pps >= 500000.0 ? 0 : 2;
}
