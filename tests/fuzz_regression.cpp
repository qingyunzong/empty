#include <ikev2/ikev2.hpp>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using namespace ikev2;

class SplitMix64 {
public:
    explicit SplitMix64(std::uint64_t seed) : state_(seed) {}

    std::uint64_t next() noexcept {
        std::uint64_t value = (state_ += 0x9e3779b97f4a7c15ULL);
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31);
    }

    std::size_t bounded(std::size_t limit) noexcept {
        return limit == 0U ? 0U : static_cast<std::size_t>(next() % limit);
    }

private:
    std::uint64_t state_;
};

std::vector<Byte> random_bytes(SplitMix64& rng, std::size_t size) {
    std::vector<Byte> result(size);
    for (Byte& byte : result) {
        byte = static_cast<Byte>(rng.next() & 0xffU);
    }
    return result;
}

std::vector<Byte> base_chain_packet() {
    SaPayloadBuilder sa;
    sa.begin_proposal(1, 1);
    sa.begin_transform(1, 12);
    sa.add_attribute_tv(14, 128);
    sa.end_transform(true);
    sa.end_proposal(true);

    MessageEncoder encoder(IkeHeaderSpec{0x1234ULL, 0x5678ULL, 9, exchange_type::IkeAuth,
                                        header_flag::Initiator});
    encoder.begin_payload(payload_type::SecurityAssociation);
    encoder.write_body(sa.body());
    encoder.end_payload();
    encoder.begin_payload(payload_type::Nonce);
    encoder.body().write_u32(0x01020304U);
    encoder.end_payload();
    return encoder.finish();
}

std::vector<Byte> base_skf_packet(std::uint16_t number, std::uint16_t total) {
    const std::vector<Byte> chunk{0x41, 0x42, 0x43, 0x44};
    MessageEncoder encoder(IkeHeaderSpec{0x1234ULL, 0x5678ULL, 9, exchange_type::IkeAuth,
                                        header_flag::Initiator});
    encoder.begin_payload(payload_type::EncryptedFragment);
    encoder.set_current_next_payload(number == 1U ? payload_type::SecurityAssociation
                                                   : payload_type::None);
    encoder.body().write_u16(number);
    encoder.body().write_u16(total);
    encoder.write_body(ByteSpan(chunk.data(), chunk.size()));
    encoder.end_payload();
    return encoder.finish();
}

void fuzz_message_decoder(SplitMix64& rng, int iterations) {
    const std::vector<Byte> base = base_chain_packet();
    const ParseOptions options{};
    MessageView message;
    std::size_t consumed = 0;

    for (int iteration = 0; iteration < iterations; ++iteration) {
        std::vector<Byte> data;
        if (iteration % 2 == 0) {
            data = random_bytes(rng, rng.bounded(512));
        } else {
            data = base;
            const std::size_t mutations = 1 + rng.bounded(12);
            for (std::size_t mutation = 0; mutation < mutations; ++mutation) {
                if (!data.empty()) {
                    data[rng.bounded(data.size())] = static_cast<Byte>(rng.next() & 0xffU);
                }
                if (rng.bounded(4) == 0 && !data.empty()) {
                    data.resize(rng.bounded(data.size() + 64));
                }
            }
        }
        (void)decode_message(ByteSpan(data), options, message);
        (void)decode_next_frame(ByteSpan(data), consumed, options, message);
    }
}

void fuzz_fragment_state(SplitMix64& rng, int iterations) {
    FragmentReassembler engine;
    FragmentOutput output;
    const FragmentGroupKey fixed_key{0x1234ULL, 0x5678ULL, 9, header_flag::Initiator};

    for (int iteration = 0; iteration < iterations; ++iteration) {
        if (iteration % 4096 == 0) {
            engine.clear();
        }
        const std::uint16_t total = static_cast<std::uint16_t>(rng.bounded(40) + 1);
        std::uint16_t number;
        switch (rng.bounded(5)) {
        case 0: number = 0; break;
        case 1: number = static_cast<std::uint16_t>(total + 1); break;
        case 2: number = static_cast<std::uint16_t>(rng.bounded(total) + 1); break;
        default: number = static_cast<std::uint16_t>(rng.bounded(total) + 1); break;
        }
        const std::size_t chunk_size = rng.bounded(160);
        const std::vector<Byte> chunk = random_bytes(rng, chunk_size);
        const FragmentGroupKey key = (iteration % 7 == 0)
                                         ? FragmentGroupKey{rng.next(), rng.next(),
                                                            static_cast<std::uint32_t>(rng.next()),
                                                            static_cast<Byte>(rng.next())}
                                         : fixed_key;
        (void)engine.submit(key, number, total, ByteSpan(chunk), output);

        std::vector<Byte> packet = random_bytes(rng, rng.bounded(256));
        FragmentMessageView fragment;
        if (parse_fragment_message(ByteSpan(packet), ParseOptions{}, fragment) == Error::Ok) {
            (void)engine.submit(fragment.header.initiator_spi == fixed_key.initiator_spi
                                    ? fixed_key
                                    : FragmentGroupKey{fragment.header.initiator_spi,
                                                       fragment.header.responder_spi,
                                                       fragment.header.message_id,
                                                       fragment.header.flags},
                               fragment.skf.fragment_number, fragment.skf.total_fragments,
                               fragment.skf.protected_content, output);
        }
    }

    FragmentPacketReceiver receiver;
    for (int iteration = 0; iteration < iterations / 4; ++iteration) {
        std::vector<Byte> packet;
        if (iteration % 3 == 0) {
            packet = base_skf_packet(static_cast<std::uint16_t>(rng.bounded(8) + 1),
                                     static_cast<std::uint16_t>(rng.bounded(8) + 1));
            for (Byte& byte : packet) {
                if (rng.bounded(3) == 0) {
                    byte = static_cast<Byte>(rng.next() & 0xffU);
                }
            }
        } else {
            packet = random_bytes(rng, rng.bounded(300));
        }
        if (iteration % 2048 == 0) {
            receiver.reassembler().clear();
        }
        (void)receiver.submit_packet(ByteSpan(packet), output);
    }
}

void explicit_attack_regressions() {
    MessageView message;
    const std::vector<Byte> parent_overrun{
        0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 3, 1, 0x20, 34, 8,
        0, 0, 0, 32, 0, 0, 0xff, 0xff};
    (void)decode_message(ByteSpan(parent_overrun), ParseOptions{}, message);

    std::vector<Byte> forged_total = base_skf_packet(1, 65535);
    FragmentPacketReceiver receiver;
    FragmentOutput output;
    (void)receiver.submit_packet(forged_total, output);

    FragmentReassembler engine;
    const std::vector<Byte> overlap_a{1};
    const std::vector<Byte> overlap_b{2, 3};
    const FragmentGroupKey key{7, 8, 9, 0};
    (void)engine.submit(key, 2, 2, overlap_a, output);
    (void)engine.submit(key, 2, 2, overlap_b, output);
    (void)engine.submit(key, 1, 2, overlap_b, output);
    (void)engine.submit(key, 1, 2, overlap_a, output);
}

} // namespace

int main(int argc, char** argv) {
    int iterations = 50'000;
    if (argc > 1) {
        iterations = std::atoi(argv[1]);
        if (iterations <= 0) {
            iterations = 50'000;
        }
    }
    SplitMix64 rng(0x517cc1b727220a95ULL);
    explicit_attack_regressions();
    fuzz_message_decoder(rng, iterations);
    fuzz_fragment_state(rng, iterations);
    std::printf("fuzz regression completed: %d decoder iterations and %d fragment iterations\n",
                iterations, iterations);
    return 0;
}
