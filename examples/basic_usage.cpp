#include <ikev2/ikev2.hpp>

#include <cstdio>
#include <vector>

int main() {
    using namespace ikev2;

    SaPayloadBuilder sa_builder;
    sa_builder.begin_proposal(1, 1);
    sa_builder.begin_transform(1, 12);
    sa_builder.add_attribute_tv(14, 128);
    sa_builder.end_transform(false);
    sa_builder.begin_transform(2, 6);
    sa_builder.end_transform(true);
    sa_builder.end_proposal(true);

    MessageEncoder encoder(IkeHeaderSpec{0x1122334455667788ULL, 0, 1, exchange_type::IkeSaInit,
                                        header_flag::Initiator});
    encoder.begin_payload(payload_type::SecurityAssociation);
    encoder.write_body(sa_builder.body());
    encoder.end_payload();

    std::vector<Byte> nonce(32, 0x42);
    encoder.begin_payload(payload_type::Nonce);
    encoder.write_body(ByteSpan(nonce.data(), nonce.size()));
    encoder.end_payload();

    const std::vector<Byte> packet = encoder.finish();
    MessageView message;
    const Error error = decode_message(packet, ParseOptions{}, message);
    if (error != Error::Ok) {
        std::fprintf(stderr, "decode failed: %s\n", error_message(error).data());
        return 1;
    }

    std::printf("decoded %zu payload(s), %zu proposal(s)\n", message.payloads.size(),
                message.sas.empty() ? 0U : message.sas.front().proposals.size());

    FragmentReassembler reassembler;
    const FragmentGroupKey key{0x1122334455667788ULL, 0, 1, header_flag::Initiator};
    const std::vector<Byte> original{1, 2, 3, 4, 5, 6, 7, 8};
    const std::vector<std::vector<Byte>> chunks{{1, 2, 3}, {4, 5}, {6, 7, 8}};
    for (std::uint16_t index = 0; index < chunks.size(); ++index) {
        FragmentOutput output;
        const Error fragment_error = reassembler.submit(
            key, static_cast<std::uint16_t>(index + 1), static_cast<std::uint16_t>(chunks.size()),
            chunks[index], output);
        if (fragment_error != Error::Ok) {
            std::fprintf(stderr, "fragment failed: %s\n", error_message(fragment_error).data());
            return 1;
        }
        if (output.complete) {
            std::printf("reassembled %zu byte(s)\n", output.completed->merged.size());
        }
    }
    return 0;
}
