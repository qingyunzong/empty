#include <ikev2/ikev2.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace ikev2;

namespace {

std::vector<Byte> build_packet() {
    SaPayloadBuilder sa;
    sa.begin_proposal(1, 1);
    sa.begin_transform(1, 12);
    sa.add_attribute_tv(14, 128);
    sa.end_transform(false);
    sa.begin_transform(2, 6);
    sa.add_attribute_tv(14, 256);
    sa.end_transform(false);
    sa.begin_transform(3, 5);
    sa.end_transform(false);
    sa.begin_transform(4, 14);
    sa.end_transform(true);
    sa.end_proposal(false);
    sa.begin_proposal(2, 2);
    sa.begin_transform(1, 12);
    sa.add_attribute_tv(14, 128);
    sa.end_transform(true);
    sa.end_proposal(true);
    const std::vector<Byte> sa_body = sa.release();

    const std::vector<Byte> key_exchange(64, 0x5a);
    const std::vector<Byte> nonce(32, 0xa5);

    MessageEncoder encoder(IkeHeaderSpec{0x0123456789abcdefULL, 0xfedcba9876543210ULL, 1234,
                                        exchange_type::IkeSaInit, header_flag::Initiator},
                           512);
    encoder.begin_payload(payload_type::SecurityAssociation);
    encoder.write_body(ByteSpan(sa_body.data(), sa_body.size()));
    encoder.end_payload();

    encoder.begin_payload(payload_type::KeyExchange);
    encoder.body().write_u16(14);
    encoder.body().write_u16(0);
    encoder.write_body(ByteSpan(key_exchange.data(), key_exchange.size()));
    encoder.end_payload();

    encoder.begin_payload(payload_type::Nonce);
    encoder.write_body(ByteSpan(nonce.data(), nonce.size()));
    encoder.end_payload();
    return encoder.finish();
}

} // namespace

int main(int argc, char** argv) {
    int iterations = 1'000'000;
    if (argc > 1) {
        iterations = std::atoi(argv[1]);
        if (iterations <= 0) {
            std::fprintf(stderr, "iterations must be positive\n");
            return 2;
        }
    }

    const std::vector<Byte> packet = build_packet();
    const ParseOptions options{};
    MessageView message;
    std::uint64_t checksum = 0;

    for (int warmup = 0; warmup < 10'000; ++warmup) {
        const Error error = decode_message(ByteSpan(packet), options, message);
        if (error != Error::Ok) {
            std::fprintf(stderr, "warmup decode failed: %s\n", ikev2::error_message(error).data());
            return 1;
        }
        checksum += message.payloads.size() + message.sas.size();
    }

    const auto start = std::chrono::steady_clock::now();
    for (int iteration = 0; iteration < iterations; ++iteration) {
        const Error error = decode_message(ByteSpan(packet), options, message);
        if (error != Error::Ok) {
            std::fprintf(stderr, "decode failed at %d: %s\n", iteration,
                         ikev2::error_message(error).data());
            return 1;
        }
        checksum += static_cast<std::uint64_t>(message.header.length) +
                    message.payloads.size() + message.sas[0].proposals.size();
        for (const auto& proposal : message.sas[0].proposals) {
            checksum += proposal.transforms.size();
        }
    }
    const auto finish = std::chrono::steady_clock::now();
    const double elapsed_seconds =
        std::chrono::duration<double>(finish - start).count();
    const double throughput = static_cast<double>(iterations) / elapsed_seconds;
    const double nanoseconds_per_message = elapsed_seconds * 1'000'000'000.0 / iterations;

    std::printf("packet_bytes=%zu\n", packet.size());
    std::printf("iterations=%d\n", iterations);
    std::printf("elapsed_seconds=%.6f\n", elapsed_seconds);
    std::printf("throughput_messages_per_second=%.0f\n", throughput);
    std::printf("nanoseconds_per_message=%.1f\n", nanoseconds_per_message);
    std::printf("checksum=%llu\n", static_cast<unsigned long long>(checksum));

    if (throughput < 400'000.0) {
        std::fprintf(stderr, "performance target missed: %.0f msg/s < 400000 msg/s\n",
                     throughput);
        return 3;
    }
    return 0;
}
