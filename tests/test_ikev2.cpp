#include <ikev2/ikev2.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace ikev2;

namespace {

int g_checks = 0;
int g_failures = 0;

void check_condition(bool condition, const char* file, int line, const char* expression) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "CHECK failed %s:%d: %s\n", file, line, expression);
    }
}

#define CHECK(condition) check_condition(static_cast<bool>(condition), __FILE__, __LINE__, #condition)
#define CHECK_ERROR(actual, expected) \
    check_condition((actual) == (expected), __FILE__, __LINE__, #actual " == " #expected)

bool equals_bytes(ByteSpan actual, const std::vector<Byte>& expected) {
    return actual.size() == expected.size() &&
           std::equal(actual.begin(), actual.end(), expected.begin());
}

std::vector<Byte> valid_sa_body() {
    const std::vector<Byte> tlv_value{0xaa, 0xbb};
    SaPayloadBuilder sa;
    sa.begin_proposal(1, 1);
    sa.begin_transform(1, 12);
    sa.add_attribute_tv(14, 128);
    sa.end_transform(false);
    sa.begin_transform(2, 6);
    sa.end_transform(true);
    sa.end_proposal(false);

    sa.begin_proposal(2, 2);
    sa.begin_transform(4, 14);
    sa.add_attribute_tlv(1, ByteSpan(tlv_value.data(), tlv_value.size()));
    sa.end_transform(true);
    sa.end_proposal(true);
    return sa.release();
}

std::vector<Byte> make_sa_message(const std::vector<Byte>& sa_body, ParseOptions options = {}) {
    (void)options;
    MessageEncoder encoder(IkeHeaderSpec{0x1122334455667788ULL, 0x99aabbccddeeff00ULL, 7,
                                        exchange_type::IkeAuth, header_flag::Response});
    encoder.begin_payload(payload_type::SecurityAssociation);
    encoder.write_body(ByteSpan(sa_body.data(), sa_body.size()));
    encoder.end_payload();
    return encoder.finish();
}

const FragmentGroupKey kSkfKey{0x1122334455667788ULL, 0x99aabbccddeeff00ULL, 42,
                               header_flag::Initiator};

std::vector<Byte> make_skf_packet(std::uint16_t fragment_number, std::uint16_t total_fragments,
                                  ByteSpan chunk, Byte inner_next = payload_type::None) {
    MessageEncoder encoder(IkeHeaderSpec{kSkfKey.initiator_spi, kSkfKey.responder_spi,
                                        kSkfKey.message_id, exchange_type::IkeAuth,
                                        kSkfKey.flags});
    encoder.begin_payload(payload_type::EncryptedFragment);
    encoder.set_current_next_payload(inner_next);
    BufferWriter& body = encoder.body();
    body.write_u16(fragment_number);
    body.write_u16(total_fragments);
    body.write_bytes(chunk);
    encoder.end_payload();
    return encoder.finish();
}

void test_valid_chain_and_sa() {
    std::puts("[test] valid chained IKEv2 message and SA substructures");
    const std::vector<Byte> sa_body = valid_sa_body();
    const std::vector<Byte> expected_tlv{0xaa, 0xbb};
    const std::vector<Byte> ke_data(32, 0x11);
    const std::vector<Byte> nonce(24, 0x22);
    const std::vector<Byte> notify_data{0xde, 0xad};

    MessageEncoder encoder(IkeHeaderSpec{0x1122334455667788ULL, 0x99aabbccddeeff00ULL, 7,
                                        exchange_type::IkeAuth, header_flag::Response});
    encoder.begin_payload(payload_type::SecurityAssociation);
    encoder.write_body(ByteSpan(sa_body.data(), sa_body.size()));
    encoder.end_payload();

    encoder.begin_payload(payload_type::KeyExchange);
    BufferWriter& ke = encoder.body();
    ke.write_u16(14);
    ke.write_u16(0);
    ke.write_bytes(ByteSpan(ke_data.data(), ke_data.size()));
    encoder.end_payload();

    encoder.begin_payload(payload_type::Nonce);
    encoder.write_body(ByteSpan(nonce.data(), nonce.size()));
    encoder.end_payload();

    encoder.begin_payload(payload_type::Notify);
    BufferWriter& notify = encoder.body();
    notify.write_u8(0);
    notify.write_u8(0);
    notify.write_u16(16384);
    notify.write_bytes(ByteSpan(notify_data.data(), notify_data.size()));
    encoder.end_payload();

    const std::vector<Byte> packet = encoder.finish();
    MessageView message;
    CHECK_ERROR(decode_message(ByteSpan(packet), ParseOptions{}, message), Error::Ok);
    CHECK(message.header.length == packet.size());
    CHECK(message.header.version == 0x20);
    CHECK(message.header.exchange_type == exchange_type::IkeAuth);
    CHECK(message.header.flags == header_flag::Response);
    CHECK(message.payloads.size() == 4U);
    CHECK(message.payloads[0].type == payload_type::SecurityAssociation);
    CHECK(message.payloads[1].type == payload_type::KeyExchange);
    CHECK(message.payloads[2].type == payload_type::Nonce);
    CHECK(message.payloads[3].type == payload_type::Notify);
    CHECK(message.payloads[1].body.size() == 36U);
    CHECK(message.payloads[2].body.size() == 24U);
    CHECK(message.sas.size() == 1U);
    CHECK(message.sas[0].proposals.size() == 2U);

    const ProposalView& first = message.sas[0].proposals[0];
    CHECK(first.last_marker == 2U);
    CHECK(first.transform_count == 2U);
    CHECK(first.transforms.size() == 2U);
    CHECK(first.transforms[0].last_marker == 3U);
    CHECK(first.transforms[0].type == 1U);
    CHECK(first.transforms[0].id == 12U);
    CHECK(first.transforms[0].attributes_parsed.size() == 1U);
    CHECK(first.transforms[0].attributes_parsed[0].tv_format);
    CHECK(first.transforms[0].attributes_parsed[0].type == 14U);
    CHECK(first.transforms[0].attributes_parsed[0].length_or_value == 128U);
    CHECK(first.transforms[1].last_marker == 0U);
    CHECK(first.transforms[1].attributes_parsed.empty());

    const ProposalView& second = message.sas[0].proposals[1];
    CHECK(second.last_marker == 0U);
    CHECK(second.protocol_id == 2U);
    CHECK(second.transforms.size() == 1U);
    CHECK(second.transforms[0].attributes_parsed.size() == 1U);
    const TransformAttributeView& attribute = second.transforms[0].attributes_parsed[0];
    CHECK(!attribute.tv_format);
    CHECK(attribute.type == 1U);
    CHECK(attribute.length_or_value == 2U);
    CHECK(equals_bytes(attribute.value, expected_tlv));

    std::vector<Byte> header_only(28, 0);
    store_be32(header_only.data() + 24, 28);
    header_only[21] = 0x20;
    header_only[22] = exchange_type::Informational;
    std::vector<Byte> stream;
    stream.insert(stream.end(), packet.begin(), packet.end());
    stream.insert(stream.end(), header_only.begin(), header_only.end());

    std::size_t consumed = 0;
    MessageView first_frame;
    CHECK_ERROR(decode_next_frame(ByteSpan(stream), consumed, ParseOptions{}, first_frame), Error::Ok);
    CHECK(consumed == packet.size());
    MessageView second_frame;
    const ByteSpan remaining_stream(stream.data() + consumed, stream.size() - consumed);
    CHECK_ERROR(decode_next_frame(remaining_stream, consumed, ParseOptions{}, second_frame),
                Error::Ok);
    CHECK(consumed == 28U);
    CHECK(second_frame.payloads.empty());
}

void test_header_and_chain_errors() {
    std::puts("[test] header and Next Payload length boundaries");
    std::vector<Byte> empty;
    MessageView message;
    CHECK_ERROR(decode_message(ByteSpan(empty), {}, message), Error::ShortInput);

    std::vector<Byte> truncated(27, 0x20);
    CHECK_ERROR(decode_message(ByteSpan(truncated), {}, message), Error::ShortInput);

    std::vector<Byte> bad_length(28, 0);
    bad_length[21] = 0x20;
    store_be32(bad_length.data() + 24, 27);
    CHECK_ERROR(decode_message(ByteSpan(bad_length), {}, message), Error::HeaderLengthInvalid);

    std::vector<Byte> over_declared(32, 0);
    over_declared[20] = payload_type::Notify;
    over_declared[21] = 0x20;
    store_be32(over_declared.data() + 24, 33);
    CHECK_ERROR(decode_message(ByteSpan(over_declared), {}, message), Error::ShortInput);

    ParseOptions small_limit;
    small_limit.max_message_bytes = 64;
    const std::vector<Byte> valid = make_sa_message(valid_sa_body());
    CHECK_ERROR(decode_message(ByteSpan(valid), small_limit, message), Error::MessageTooLarge);

    std::vector<Byte> payload_overrun(32, 0);
    payload_overrun[20] = payload_type::Notify;
    payload_overrun[21] = 0x20;
    store_be32(payload_overrun.data() + 24, 32);
    store_be16(payload_overrun.data() + 28 + 2, 32);
    CHECK_ERROR(decode_message(ByteSpan(payload_overrun), {}, message),
                Error::PayloadLengthExceedsMessage);

    std::vector<Byte> payload_too_short(32, 0);
    payload_too_short[20] = payload_type::Notify;
    payload_too_short[21] = 0x20;
    store_be32(payload_too_short.data() + 24, 32);
    store_be16(payload_too_short.data() + 28 + 2, 3);
    CHECK_ERROR(decode_message(ByteSpan(payload_too_short), {}, message),
                Error::PayloadLengthInvalid);

    std::vector<Byte> zero_next_trailing(40, 0);
    zero_next_trailing[20] = payload_type::Notify;
    zero_next_trailing[21] = 0x20;
    store_be32(zero_next_trailing.data() + 24, 40);
    zero_next_trailing[28] = payload_type::None;
    store_be16(zero_next_trailing.data() + 30, 8);
    ParseOptions no_sa_details;
    no_sa_details.parse_sa_details = false;
    CHECK_ERROR(decode_message(ByteSpan(zero_next_trailing), no_sa_details, message),
                Error::ChainNextPayloadInvalid);

    std::vector<Byte> dangling_next(36, 0);
    dangling_next[20] = payload_type::Notify;
    dangling_next[21] = 0x20;
    store_be32(dangling_next.data() + 24, 36);
    dangling_next[28] = payload_type::SecurityAssociation;
    store_be16(dangling_next.data() + 30, 8);
    CHECK_ERROR(decode_message(ByteSpan(dangling_next), no_sa_details, message),
                Error::ChainNextPayloadInvalid);

    std::vector<Byte> reserved_bits(32, 0);
    reserved_bits[20] = payload_type::Notify;
    reserved_bits[21] = 0x20;
    reserved_bits[29] = 0x01;
    store_be32(reserved_bits.data() + 24, 32);
    store_be16(reserved_bits.data() + 30, 4);
    CHECK_ERROR(decode_message(ByteSpan(reserved_bits), {}, message), Error::BadReservedBits);

    ParseOptions ignore_reserved;
    ignore_reserved.enforce_reserved_zero = false;
    ignore_reserved.parse_sa_details = false;
    CHECK_ERROR(decode_message(ByteSpan(reserved_bits), ignore_reserved, message), Error::Ok);

    std::vector<Byte> trailing_packet = make_sa_message(valid_sa_body());
    trailing_packet.push_back(0x7f);
    CHECK_ERROR(decode_message(ByteSpan(trailing_packet), ParseOptions{}, message),
                Error::ChainLengthMismatch);
    ParseOptions allow_trailing;
    allow_trailing.allow_trailing_bytes = true;
    CHECK_ERROR(decode_message(ByteSpan(trailing_packet), allow_trailing, message), Error::Ok);
}

void test_sa_malformed_structures() {
    std::puts("[test] SA proposal/transform marker and attribute rejection");
    MessageView message;

    CHECK_ERROR(decode_message(ByteSpan(make_sa_message({})), {}, message),
                Error::SaBodyTruncated);

    const std::vector<Byte> short_proposal(4, 0);
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(short_proposal)), {}, message),
                Error::ProposalHeaderTruncated);

    std::vector<Byte> proposal_length_small(8, 0);
    proposal_length_small[2] = 0;
    proposal_length_small[3] = 7;
    proposal_length_small[7] = 1;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(proposal_length_small)), {}, message),
                Error::ProposalLengthInvalid);

    std::vector<Byte> proposal_overrun(8, 0);
    store_be16(proposal_overrun.data() + 2, 32);
    proposal_overrun[7] = 1;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(proposal_overrun)), {}, message),
                Error::ProposalLengthInvalid);

    std::vector<Byte> bad_proposal_marker(8, 0);
    bad_proposal_marker[0] = 1;
    store_be16(bad_proposal_marker.data() + 2, 8);
    bad_proposal_marker[7] = 1;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(bad_proposal_marker)), {}, message),
                Error::ProposalMarkerMismatch);

    std::vector<Byte> marker_zero_with_trailing = valid_sa_body();
    marker_zero_with_trailing.insert(marker_zero_with_trailing.end(), 8, 0);
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(marker_zero_with_trailing)), {}, message),
                Error::ProposalMarkerMismatch);

    std::vector<Byte> one_transform_body{
        0x00, 0x00, 0x00, 0x10, 0x01, 0x01, 0x00, 0x01,
        0x00, 0x00, 0x00, 0x08, 0x01, 0x00, 0x0c, 0x00};
    std::vector<Byte> marker_two_at_end = one_transform_body;
    marker_two_at_end[0] = 2;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(marker_two_at_end)), {}, message),
                Error::ProposalMarkerMismatch);

    std::vector<Byte> bad_transform_marker = one_transform_body;
    bad_transform_marker[8] = 3;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(bad_transform_marker)), {}, message),
                Error::TransformMarkerMismatch);

    bad_transform_marker[8] = 1;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(bad_transform_marker)), {}, message),
                Error::TransformMarkerMismatch);

    std::vector<Byte> transform_overrun = one_transform_body;
    store_be16(transform_overrun.data() + 10, 20);
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(transform_overrun)), {}, message),
                Error::TransformLengthInvalid);

    SaPayloadBuilder zero_attribute_sa;
    zero_attribute_sa.begin_proposal(1, 1);
    zero_attribute_sa.begin_transform(1, 12);
    zero_attribute_sa.add_attribute_tlv(14, {});
    zero_attribute_sa.end_transform(true);
    zero_attribute_sa.end_proposal(true);
    const std::vector<Byte> zero_attribute_body = zero_attribute_sa.release();
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(zero_attribute_body)), {}, message),
                Error::TransformAttributeInvalid);

    ParseOptions allow_zero_attributes;
    allow_zero_attributes.reject_zero_length_transform_attribute = false;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(zero_attribute_body)),
                               allow_zero_attributes, message),
                Error::Ok);
    CHECK(message.sas[0].proposals[0].transforms[0].attributes_parsed[0].value.empty());

    SaPayloadBuilder truncated_attribute_sa;
    const std::vector<Byte> attr_value{0xaa, 0xbb};
    truncated_attribute_sa.begin_proposal(1, 1);
    truncated_attribute_sa.begin_transform(1, 12);
    truncated_attribute_sa.add_attribute_tlv(1, ByteSpan(attr_value.data(), attr_value.size()));
    truncated_attribute_sa.end_transform(true);
    truncated_attribute_sa.end_proposal(true);
    std::vector<Byte> truncated_attribute_body = truncated_attribute_sa.release();
    truncated_attribute_body[19] = 8;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(truncated_attribute_body)), {}, message),
                Error::TransformAttributeTruncated);

    SaPayloadBuilder zero_key_tv_sa;
    zero_key_tv_sa.begin_proposal(1, 1);
    zero_key_tv_sa.begin_transform(1, 12);
    zero_key_tv_sa.add_attribute_tv(14, 0);
    zero_key_tv_sa.end_transform(true);
    zero_key_tv_sa.end_proposal(true);
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(zero_key_tv_sa.release())), {}, message),
                Error::TransformAttributeInvalid);

    SaPayloadBuilder empty_transform_list_sa;
    empty_transform_list_sa.begin_proposal(1, 1);
    empty_transform_list_sa.end_proposal(true);
    const std::vector<Byte> empty_transform_body = empty_transform_list_sa.release();
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(empty_transform_body)), {}, message),
                Error::ProposalCountMismatch);
    ParseOptions allow_empty_transforms;
    allow_empty_transforms.require_nonempty_transform_list = false;
    CHECK_ERROR(decode_message(ByteSpan(make_sa_message(empty_transform_body)),
                               allow_empty_transforms, message),
                Error::Ok);
}

void test_skf_wire_validation() {
    std::puts("[test] SKF wire header validation");
    const std::vector<Byte> chunk{1, 2, 3};
    FragmentMessageView fragment;
    const std::vector<Byte> valid_skf_packet =
        make_skf_packet(1, 3, chunk, payload_type::SecurityAssociation);
    CHECK_ERROR(parse_fragment_message(ByteSpan(valid_skf_packet), ParseOptions{}, fragment),
                Error::Ok);
    CHECK(fragment.skf.fragment_number == 1U);
    CHECK(fragment.skf.total_fragments == 3U);
    CHECK(equals_bytes(fragment.skf.protected_content, chunk));
    CHECK(fragment.payload.next_payload == payload_type::SecurityAssociation);

    CHECK_ERROR(parse_fragment_message(make_skf_packet(0, 3, chunk), ParseOptions{}, fragment),
                Error::SkfNumberInvalid);
    CHECK_ERROR(parse_fragment_message(make_skf_packet(1, 0, chunk), ParseOptions{}, fragment),
                Error::SkfTotalInvalid);
    CHECK_ERROR(parse_fragment_message(make_skf_packet(4, 3, chunk), ParseOptions{}, fragment),
                Error::SkfNumberInvalid);

    MessageEncoder truncated_encoder(IkeHeaderSpec{kSkfKey.initiator_spi, kSkfKey.responder_spi,
                                                   kSkfKey.message_id,
                                                   exchange_type::IkeAuth, kSkfKey.flags});
    truncated_encoder.begin_payload(payload_type::EncryptedFragment);
    truncated_encoder.body().write_u8(1);
    truncated_encoder.body().write_u8(2);
    truncated_encoder.body().write_u8(3);
    truncated_encoder.end_payload();
    CHECK_ERROR(parse_fragment_message(truncated_encoder.finish(), ParseOptions{}, fragment),
                Error::SkfHeaderTruncated);

    MessageView plain_message;
    const std::vector<Byte> plain = make_sa_message(valid_sa_body());
    CHECK_ERROR(decode_message(plain, ParseOptions{}, plain_message), Error::Ok);
    CHECK_ERROR(parse_fragment_message(plain, ParseOptions{}, fragment),
                Error::MissingFragmentPayload);

    const std::vector<Byte> sk_body{0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80};
    MessageEncoder sk_encoder(IkeHeaderSpec{kSkfKey.initiator_spi, kSkfKey.responder_spi,
                                           kSkfKey.message_id, exchange_type::IkeAuth,
                                           kSkfKey.flags});
    sk_encoder.begin_payload(payload_type::Encrypted);
    sk_encoder.set_current_next_payload(payload_type::IdentificationInitiator);
    sk_encoder.body().write_bytes(ByteSpan(sk_body.data(), sk_body.size()));
    sk_encoder.end_payload();
    const std::vector<Byte> sk_packet = sk_encoder.finish();
    MessageView sk_message;
    CHECK_ERROR(decode_message(ByteSpan(sk_packet), ParseOptions{}, sk_message), Error::Ok);
    CHECK(sk_message.payloads.size() == 1U);
    CHECK(sk_message.payloads[0].type == payload_type::Encrypted);
    CHECK(sk_message.payloads[0].next_payload ==
          payload_type::IdentificationInitiator);
    CHECK(equals_bytes(sk_message.payloads[0].body, sk_body));
}

void test_reassembly_order_duplicates_and_reset() {
    std::puts("[test] RFC 7383 ordering, duplicates, conflicts and total reset");
    FragmentLimits limits;
    FragmentReassembler reassembler(limits);
    const std::array<std::vector<Byte>, 3> chunks{
        std::vector<Byte>{0x10, 0x11, 0x12}, std::vector<Byte>{0x20, 0x21},
        std::vector<Byte>{0x30, 0x31, 0x32}};
    const std::vector<Byte> expected{0x10, 0x11, 0x12, 0x20, 0x21, 0x30, 0x31, 0x32};

    FragmentOutput output;
    CHECK_ERROR(reassembler.submit(kSkfKey, 3, 3, chunks[2], output), Error::Ok);
    CHECK(output.event == FragmentEvent::Accepted);
    CHECK(!output.complete);
    CHECK_ERROR(reassembler.submit(kSkfKey, 1, 3, chunks[0], output), Error::Ok);
    CHECK(!output.complete);
    CHECK_ERROR(reassembler.submit(kSkfKey, 2, 3, chunks[1], output), Error::Ok);
    CHECK(output.event == FragmentEvent::Completed);
    CHECK(output.complete && output.completed->merged == expected);
    CHECK(output.completed->parts.size() == 3U);
    CHECK(output.completed->parts[0].number == 1U);
    CHECK(output.completed->parts[2].number == 3U);
    CHECK(reassembler.stats().groups == 0U);

    FragmentReassembler duplicate_engine;
    FragmentOutput duplicate_output;
    CHECK_ERROR(duplicate_engine.submit(kSkfKey, 1, 3, chunks[0], duplicate_output), Error::Ok);
    CHECK_ERROR(duplicate_engine.submit(kSkfKey, 1, 3, chunks[0], duplicate_output), Error::Ok);
    CHECK(duplicate_output.event == FragmentEvent::Duplicate);
    CHECK(!duplicate_output.duplicate_conflict);
    CHECK_ERROR(duplicate_engine.submit(kSkfKey, 1, 3, std::vector<Byte>{0xff}, duplicate_output),
                Error::Ok);
    CHECK(duplicate_output.event == FragmentEvent::Duplicate);
    CHECK(duplicate_output.duplicate_conflict);
    CHECK_ERROR(duplicate_engine.submit(kSkfKey, 2, 3, chunks[1], duplicate_output), Error::Ok);
    CHECK_ERROR(duplicate_engine.submit(kSkfKey, 3, 3, chunks[2], duplicate_output), Error::Ok);
    CHECK(duplicate_output.complete);
    CHECK(duplicate_output.completed->merged == expected);

    FragmentReassembler reset_engine;
    FragmentOutput reset_output;
    CHECK_ERROR(reset_engine.submit(kSkfKey, 1, 3, chunks[0], reset_output), Error::Ok);
    CHECK_ERROR(reset_engine.submit(kSkfKey, 2, 3, chunks[1], reset_output), Error::Ok);
    CHECK_ERROR(reset_engine.submit(kSkfKey, 1, 5, chunks[0], reset_output), Error::Ok);
    CHECK(reset_output.event == FragmentEvent::Replaced);
    CHECK(reset_engine.stats().groups == 1U);
    const std::array<std::vector<Byte>, 5> five_chunks{
        chunks[0], chunks[1], chunks[2], std::vector<Byte>{0x40}, std::vector<Byte>{0x50}};
    for (std::uint16_t number = 2; number <= 5; ++number) {
        CHECK_ERROR(reset_engine.submit(kSkfKey, number, 5, five_chunks[number - 1], reset_output),
                    Error::Ok);
    }
    CHECK(reset_output.complete);
    const std::vector<Byte> expected_five{0x10, 0x11, 0x12, 0x20, 0x21, 0x30, 0x31,
                                         0x32, 0x40, 0x50};
    CHECK(reset_output.completed->merged == expected_five);

    FragmentLimits reject_limits;
    reject_limits.total_mismatch = TotalMismatchPolicy::Reject;
    FragmentReassembler reject_engine(reject_limits);
    FragmentOutput mismatch_output;
    CHECK_ERROR(reject_engine.submit(kSkfKey, 1, 5, chunks[0], mismatch_output), Error::Ok);
    CHECK_ERROR(reject_engine.submit(kSkfKey, 1, 3, chunks[0], mismatch_output),
                Error::FragmentTotalMismatch);
    CHECK(reject_engine.stats().groups == 1U);

    FragmentReassembler forged_engine;
    FragmentOutput forged_output;
    CHECK_ERROR(forged_engine.submit(kSkfKey, 1, 65535, chunks[0], forged_output),
                Error::FragmentTotalTooLarge);
    CHECK(forged_engine.stats().groups == 0U);
    CHECK(forged_engine.stats().stored_bytes == 0U);

    FragmentPacketReceiver receiver;
    std::vector<Byte> packet1 = make_skf_packet(1, 3, chunks[0], payload_type::SecurityAssociation);
    std::vector<Byte> packet2 = make_skf_packet(2, 3, chunks[1]);
    std::vector<Byte> packet3 = make_skf_packet(3, 3, chunks[2]);
    FragmentOutput receiver_output;
    CHECK_ERROR(receiver.submit_packet(packet3, receiver_output), Error::Ok);
    CHECK_ERROR(receiver.submit_packet(packet1, receiver_output), Error::Ok);
    CHECK_ERROR(receiver.submit_packet(packet2, receiver_output), Error::Ok);
    CHECK(receiver_output.complete);
    CHECK(receiver_output.completed->merged == expected);
}

void test_quota_ttl_and_registry() {
    std::puts("[test] quotas, TTL reclamation and session registry isolation");
    FragmentLimits group_bytes_limits;
    group_bytes_limits.max_group_bytes = 4;
    FragmentReassembler group_bytes_engine(group_bytes_limits);
    FragmentOutput output;
    CHECK_ERROR(group_bytes_engine.submit(FragmentGroupKey{1, 1, 1, 0}, 1, 2,
                                          std::vector<Byte>{1, 2, 3, 4, 5}, output),
                Error::FragmentGroupBytesLimit);
    CHECK(group_bytes_engine.stats().groups == 0U);

    FragmentLimits session_limits;
    session_limits.max_session_bytes = 10;
    session_limits.max_group_bytes = 1024;
    FragmentReassembler session_engine(session_limits);
    CHECK_ERROR(session_engine.submit(FragmentGroupKey{2, 2, 2, 0}, 1, 4,
                                     std::vector<Byte>(6, 1), output),
                Error::Ok);
    CHECK_ERROR(session_engine.submit(FragmentGroupKey{2, 2, 2, 0}, 2, 4,
                                     std::vector<Byte>(6, 2), output),
                Error::FragmentSessionBytesLimit);
    CHECK(session_engine.stats().stored_bytes == 6U);

    FragmentLimits group_count_limits;
    group_count_limits.max_groups = 2;
    FragmentReassembler group_count_engine(group_count_limits);
    CHECK_ERROR(group_count_engine.submit(FragmentGroupKey{3, 0, 1, 0}, 1, 2,
                                          std::vector<Byte>{1}, output),
                Error::Ok);
    CHECK_ERROR(group_count_engine.submit(FragmentGroupKey{3, 0, 2, 0}, 1, 2,
                                          std::vector<Byte>{2}, output),
                Error::Ok);
    CHECK_ERROR(group_count_engine.submit(FragmentGroupKey{3, 0, 3, 0}, 1, 2,
                                          std::vector<Byte>{3}, output),
                Error::FragmentGroupLimit);
    CHECK(group_count_engine.stats().groups == 2U);

    auto global_budget = std::make_shared<MemoryBudget>(11);
    FragmentLimits global_limits;
    global_limits.max_session_bytes = 1024;
    FragmentReassembler global_engine(global_limits, global_budget);
    CHECK_ERROR(global_engine.submit(FragmentGroupKey{4, 0, 1, 0}, 1, 2,
                                     std::vector<Byte>(6, 1), output),
                Error::Ok);
    CHECK_ERROR(global_engine.submit(FragmentGroupKey{4, 0, 2, 0}, 1, 2,
                                     std::vector<Byte>(6, 2), output),
                Error::FragmentGlobalBytesLimit);
    CHECK(global_budget->used() == 6U);

    FragmentLimits ttl_limits;
    ttl_limits.max_group_age = std::chrono::milliseconds(10);
    FragmentReassembler ttl_engine(ttl_limits);
    const FragmentTimePoint now = FragmentClock::now();
    CHECK_ERROR(ttl_engine.submit(FragmentGroupKey{5, 0, 1, 0}, 1, 2,
                                   std::vector<Byte>{1, 2}, output, now),
                Error::Ok);
    CHECK(ttl_engine.stats().groups == 1U);
    CHECK_ERROR(ttl_engine.sweep(now + std::chrono::hours(1)), Error::Ok);
    CHECK(ttl_engine.stats().groups == 0U);
    CHECK(ttl_engine.stats().stored_bytes == 0U);

    FragmentSessionRegistry registry(FragmentLimits{}, 1024);
    auto session_a = registry.session("session-a");
    auto session_b = registry.session("session-b");
    CHECK(registry.size() == 2U);
    const std::vector<Byte> chunk_a{0xa};
    const std::vector<Byte> chunk_b{0xb, 0xc};
    FragmentOutput output_a;
    FragmentOutput output_b;
    CHECK_ERROR(session_a->submit(FragmentGroupKey{10, 0, 1, 0}, 1, 1, chunk_a, output_a),
                Error::Ok);
    CHECK(output_a.complete);
    CHECK(output_a.completed->merged == chunk_a);
    CHECK_ERROR(session_b->submit(FragmentGroupKey{10, 0, 1, 0}, 1, 1, chunk_b, output_b),
                Error::Ok);
    CHECK(output_b.complete);
    CHECK(output_b.completed->merged == chunk_b);
    CHECK(session_a->stats().groups == 0U);
    CHECK(session_b->stats().groups == 0U);
    CHECK(registry.remove("session-a"));
    CHECK(registry.size() == 1U);
    CHECK(registry.session("session-a") != session_a);
}

void concurrent_worker(FragmentReassembler& engine, int thread_id, int group_count,
                       std::atomic<int>& failures) {
    const std::array<std::uint16_t, 4> order{4, 1, 3, 2};
    for (int group = 0; group < group_count; ++group) {
        FragmentGroupKey key{static_cast<std::uint64_t>(thread_id + 100),
                             static_cast<std::uint64_t>(group + 1),
                             static_cast<std::uint32_t>(group + 1),
                             static_cast<Byte>(thread_id)};
        std::array<std::vector<Byte>, 4> chunks;
        std::vector<Byte> expected;
        for (std::uint16_t index = 0; index < 4; ++index) {
            chunks[index] = {static_cast<Byte>(thread_id), static_cast<Byte>(group),
                             static_cast<Byte>(index + 1)};
            expected.insert(expected.end(), chunks[index].begin(), chunks[index].end());
        }
        FragmentOutput output;
        for (std::uint16_t number : order) {
            const Error error = engine.submit(key, number, 4, chunks[number - 1], output);
            if (error != Error::Ok) {
                failures.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        if (!output.complete || output.completed->merged != expected) {
            failures.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void test_concurrent_sessions() {
    std::puts("[test] concurrent sessions and shared reassembler isolation");
    constexpr int thread_count = 8;
    constexpr int groups_per_thread = 80;

    std::vector<std::thread> threads;
    std::vector<std::unique_ptr<FragmentReassembler>> engines;
    std::atomic<int> failures{0};
    for (int thread = 0; thread < thread_count; ++thread) {
        engines.push_back(std::make_unique<FragmentReassembler>());
        threads.emplace_back(concurrent_worker, std::ref(*engines.back()), thread,
                             groups_per_thread, std::ref(failures));
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(failures.load() == 0);
    for (const auto& engine : engines) {
        CHECK(engine->stats().groups == 0U);
        CHECK(engine->stats().stored_bytes == 0U);
    }

    FragmentReassembler shared_engine;
    threads.clear();
    engines.clear();
    failures.store(0);
    for (int thread = 0; thread < thread_count; ++thread) {
        threads.emplace_back(concurrent_worker, std::ref(shared_engine), thread,
                             groups_per_thread, std::ref(failures));
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(failures.load() == 0);
    CHECK(shared_engine.stats().groups == 0U);
    CHECK(shared_engine.stats().stored_bytes == 0U);
}

} // namespace

int main() {
    test_valid_chain_and_sa();
    test_header_and_chain_errors();
    test_sa_malformed_structures();
    test_skf_wire_validation();
    test_reassembly_order_duplicates_and_reset();
    test_quota_ttl_and_registry();
    test_concurrent_sessions();
    std::printf("\n%s: %d checks, %d failures\n",
                g_failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
