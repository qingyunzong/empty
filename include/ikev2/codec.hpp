#pragma once

#include "ikev2/core.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace ikev2 {

namespace payload_type {
constexpr Byte None = 0;
constexpr Byte SecurityAssociation = 1;
constexpr Byte KeyExchange = 2;
constexpr Byte IdentificationInitiator = 3;
constexpr Byte IdentificationResponder = 4;
constexpr Byte Certificate = 5;
constexpr Byte CertificateRequest = 6;
constexpr Byte Authentication = 7;
constexpr Byte Nonce = 8;
constexpr Byte Notify = 9;
constexpr Byte Delete = 10;
constexpr Byte VendorId = 11;
constexpr Byte TrafficSelectorInitiator = 12;
constexpr Byte TrafficSelectorResponder = 13;
constexpr Byte Encrypted = 46;
constexpr Byte EncryptedFragment = 53;
} // namespace payload_type

namespace exchange_type {
constexpr Byte IkeSaInit = 34;
constexpr Byte IkeAuth = 35;
constexpr Byte CreateChildSa = 36;
constexpr Byte Informational = 37;
} // namespace exchange_type

namespace header_flag {
constexpr Byte Initiator = 0x08;
constexpr Byte VersionCapable = 0x10;
constexpr Byte Response = 0x20;
} // namespace header_flag

constexpr bool is_encrypted_payload(Byte type) noexcept {
    return type == payload_type::Encrypted || type == payload_type::EncryptedFragment;
}

struct ParseOptions {
    bool require_ikev2_major = true;
    bool validate_known_exchange = false;
    bool enforce_reserved_zero = true;
    bool strict_substructure_markers = true;
    bool require_nonempty_transform_list = true;
    bool reject_zero_length_transform_attribute = true;
    bool parse_sa_details = true;
    bool allow_trailing_bytes = false;
    std::size_t max_message_bytes = 16U * 1024U * 1024U;
};

struct IkeHeaderView {
    std::uint64_t initiator_spi = 0;
    std::uint64_t responder_spi = 0;
    std::uint32_t message_id = 0;
    Byte next_payload = payload_type::None;
    Byte version = 0;
    Byte exchange_type = 0;
    Byte flags = 0;
    std::uint32_t length = 0;
};

struct PayloadView {
    Byte type = payload_type::None;
    Byte next_payload = payload_type::None;
    bool critical = false;
    std::uint16_t length = 0;
    ByteSpan header;
    ByteSpan body;
};

struct TransformAttributeView {
    std::uint16_t type = 0;
    bool tv_format = false;
    std::uint16_t length_or_value = 0;
    ByteSpan raw;
    ByteSpan value;
};

struct TransformView {
    Byte last_marker = 0;
    std::uint16_t length = 0;
    Byte type = 0;
    std::uint16_t id = 0;
    Byte reserved = 0;
    ByteSpan attributes;
    std::vector<TransformAttributeView> attributes_parsed;
};

struct ProposalView {
    Byte last_marker = 0;
    std::uint16_t length = 0;
    Byte number = 0;
    Byte protocol_id = 0;
    Byte spi_size = 0;
    Byte transform_count = 0;
    ByteSpan spi;
    std::vector<TransformView> transforms;
};

struct SaView {
    ByteSpan body;
    std::vector<ProposalView> proposals;
};

struct MessageView {
    IkeHeaderView header;
    ByteSpan raw;
    std::vector<PayloadView> payloads;
    std::vector<SaView> sas;
};

inline Error decode_ike_header(ByteSpan data, const ParseOptions& options, IkeHeaderView& header) {
    if (data.size() < 28U) {
        return Error::ShortInput;
    }
    header.initiator_spi = load_be64(data.data());
    header.responder_spi = load_be64(data.data() + 8);
    header.message_id = load_be32(data.data() + 16);
    header.next_payload = data[20];
    header.version = data[21];
    header.exchange_type = data[22];
    header.flags = data[23];
    header.length = load_be32(data.data() + 24);

    if (header.length < 28U) {
        return Error::HeaderLengthInvalid;
    }
    if (options.max_message_bytes != 0U &&
        static_cast<std::size_t>(header.length) > options.max_message_bytes) {
        return Error::MessageTooLarge;
    }
    if (options.require_ikev2_major && (header.version >> 4) != 2U) {
        return Error::BadVersion;
    }
    if (options.validate_known_exchange) {
        const Byte exchange = header.exchange_type;
        if (exchange != exchange_type::IkeSaInit && exchange != exchange_type::IkeAuth &&
            exchange != exchange_type::CreateChildSa && exchange != exchange_type::Informational) {
            return Error::BadExchangeType;
        }
    }
    return Error::Ok;
}

inline Error parse_transform_attributes(ByteSpan attributes, const ParseOptions& options,
                                       std::vector<TransformAttributeView>& output) {
    std::size_t offset = 0;
    while (offset < attributes.size()) {
        if (attributes.size() - offset < 4U) {
            return Error::TransformAttributeTruncated;
        }
        const Byte* cursor = attributes.data() + offset;
        const std::uint16_t type_word = load_be16(cursor);
        const bool tv_format = (type_word & 0x8000U) != 0;
        const std::uint16_t attribute_type = static_cast<std::uint16_t>(type_word & 0x7fffU);
        const std::uint16_t length_or_value = load_be16(cursor + 2);

        TransformAttributeView attribute;
        attribute.type = attribute_type;
        attribute.tv_format = tv_format;
        attribute.length_or_value = length_or_value;
        attribute.raw = attributes.subspan(offset, 4U);

        std::size_t total_length = 4U;
        if (tv_format) {
            attribute.value = attributes.subspan(offset + 2U, 2U);
            if (attribute_type == 14U && length_or_value == 0U) {
                return Error::TransformAttributeInvalid;
            }
        } else {
            const std::size_t value_length = static_cast<std::size_t>(length_or_value);
            total_length = 4U + value_length;
            if (value_length == 0U && options.reject_zero_length_transform_attribute) {
                return Error::TransformAttributeInvalid;
            }
            if (value_length > attributes.size() - offset - 4U) {
                return Error::TransformAttributeTruncated;
            }
            attribute.value = attributes.subspan(offset + 4U, value_length);
        }

        output.push_back(std::move(attribute));
        offset += total_length;
        if (offset > attributes.size()) {
            return Error::TransformAttributeTruncated;
        }
    }
    return Error::Ok;
}

inline Error parse_transforms(ByteSpan proposal_body, std::size_t transform_start,
                              std::size_t proposal_end, Byte declared_count,
                              const ParseOptions& options, std::vector<TransformView>& transforms) {
    std::size_t offset = transform_start;
    for (Byte index = 0; index < declared_count; ++index) {
        if (proposal_end - offset < 8U) {
            return Error::TransformHeaderTruncated;
        }
        const Byte* cursor = proposal_body.data() + offset;
        const Byte marker = cursor[0];
        const std::uint16_t length = load_be16(cursor + 2);
        if (length < 8U) {
            return Error::TransformLengthInvalid;
        }
        const std::size_t transform_end = offset + length;
        if (transform_end > proposal_end) {
            return Error::TransformLengthInvalid;
        }

        if (options.strict_substructure_markers) {
            const bool last_declared = (index + 1U == declared_count);
            if (marker != 0U && marker != 3U) {
                return Error::TransformMarkerMismatch;
            }
            if (last_declared && marker != 0U) {
                return Error::TransformMarkerMismatch;
            }
            if (!last_declared && marker != 3U) {
                return Error::TransformMarkerMismatch;
            }
            if (marker == 0U && transform_end != proposal_end) {
                return Error::TransformMarkerMismatch;
            }
            if (marker == 3U && transform_end >= proposal_end) {
                return Error::TransformMarkerMismatch;
            }
        }

        TransformView transform;
        transform.last_marker = marker;
        transform.length = length;
        transform.type = cursor[4];
        transform.id = load_be16(cursor + 5);
        transform.reserved = cursor[7];
        transform.attributes = proposal_body.subspan(offset + 8U, length - 8U);

        const Error attribute_error =
            parse_transform_attributes(transform.attributes, options, transform.attributes_parsed);
        if (attribute_error != Error::Ok) {
            return attribute_error;
        }

        transforms.push_back(std::move(transform));
        offset = transform_end;
    }

    if (offset != proposal_end) {
        return Error::TransformCountMismatch;
    }
    return Error::Ok;
}

inline Error parse_sa(ByteSpan sa_body, const ParseOptions& options, SaView& sa) {
    sa = SaView{};
    sa.body = sa_body;
    std::size_t offset = 0;

    while (offset < sa_body.size()) {
        if (sa_body.size() - offset < 8U) {
            return Error::ProposalHeaderTruncated;
        }
        const Byte* cursor = sa_body.data() + offset;
        const Byte marker = cursor[0];
        const std::uint16_t length = load_be16(cursor + 2);
        const Byte spi_size = cursor[6];
        const Byte transform_count = cursor[7];

        if (length < 8U + static_cast<std::uint16_t>(spi_size)) {
            return Error::ProposalLengthInvalid;
        }
        const std::size_t proposal_end = offset + length;
        if (proposal_end > sa_body.size()) {
            return Error::ProposalLengthInvalid;
        }
        if (options.require_nonempty_transform_list && transform_count == 0U) {
            return Error::ProposalCountMismatch;
        }

        if (options.strict_substructure_markers) {
            if (marker != 0U && marker != 2U) {
                return Error::ProposalMarkerMismatch;
            }
            if (marker == 0U && proposal_end != sa_body.size()) {
                return Error::ProposalMarkerMismatch;
            }
            if (marker == 2U && proposal_end >= sa_body.size()) {
                return Error::ProposalMarkerMismatch;
            }
            if (marker == 2U && sa_body.size() - proposal_end < 4U) {
                return Error::ProposalMarkerMismatch;
            }
        }

        ProposalView proposal;
        proposal.last_marker = marker;
        proposal.length = length;
        proposal.number = cursor[4];
        proposal.protocol_id = cursor[5];
        proposal.spi_size = spi_size;
        proposal.transform_count = transform_count;
        proposal.spi = sa_body.subspan(offset + 8U, spi_size);

        const std::size_t transform_start = offset + 8U + static_cast<std::size_t>(spi_size);
        const Error transform_error = parse_transforms(
            sa_body, transform_start, proposal_end, transform_count, options, proposal.transforms);
        if (transform_error != Error::Ok) {
            return transform_error;
        }

        sa.proposals.push_back(std::move(proposal));
        offset = proposal_end;
    }

    if (sa.proposals.empty()) {
        return Error::SaBodyTruncated;
    }
    return Error::Ok;
}

inline Error decode_message(ByteSpan data, const ParseOptions& options, MessageView& message) {
    message = MessageView{};
    Error header_error = decode_ike_header(data, options, message.header);
    if (header_error != Error::Ok) {
        return header_error;
    }
    if (static_cast<std::size_t>(message.header.length) > data.size()) {
        return Error::ShortInput;
    }
    if (!options.allow_trailing_bytes && data.size() != static_cast<std::size_t>(message.header.length)) {
        return Error::ChainLengthMismatch;
    }

    message.raw = data.subspan(0, message.header.length);
    const ByteSpan message_bytes = message.raw;
    std::size_t offset = 28U;
    Byte expected_type = message.header.next_payload;

    if (expected_type == payload_type::None) {
        return message_bytes.size() == 28U ? Error::Ok : Error::ChainNextPayloadInvalid;
    }

    while (offset < message_bytes.size()) {
        if (message_bytes.size() - offset < 4U) {
            return Error::PayloadHeaderTruncated;
        }
        const Byte* header = message_bytes.data() + offset;
        const Byte next_payload = header[0];
        const Byte critical_byte = header[1];
        const std::uint16_t payload_length = load_be16(header + 2);

        if (payload_length < 4U) {
            return Error::PayloadLengthInvalid;
        }
        const std::size_t payload_end = offset + static_cast<std::size_t>(payload_length);
        if (payload_end > message_bytes.size()) {
            return Error::PayloadLengthExceedsMessage;
        }
        if (options.enforce_reserved_zero && (critical_byte & 0x7fU) != 0U) {
            return Error::BadReservedBits;
        }

        PayloadView payload;
        payload.type = expected_type;
        payload.next_payload = next_payload;
        payload.critical = (critical_byte & 0x80U) != 0;
        payload.length = payload_length;
        payload.header = message_bytes.subspan(offset, 4U);
        payload.body = message_bytes.subspan(offset + 4U, payload_length - 4U);

        if (options.parse_sa_details && payload.type == payload_type::SecurityAssociation) {
            SaView sa;
            const Error sa_error = parse_sa(payload.body, options, sa);
            if (sa_error != Error::Ok) {
                return sa_error;
            }
            message.sas.push_back(std::move(sa));
        }

        message.payloads.push_back(std::move(payload));
        offset = payload_end;

        if (is_encrypted_payload(expected_type)) {
            if (offset != message_bytes.size()) {
                return Error::EncryptedPayloadNotLast;
            }
            break;
        }

        if (next_payload == payload_type::None) {
            if (offset != message_bytes.size()) {
                return Error::ChainNextPayloadInvalid;
            }
            break;
        }
        if (offset == message_bytes.size()) {
            return Error::ChainNextPayloadInvalid;
        }
        expected_type = next_payload;
    }

    if (offset != message_bytes.size()) {
        return Error::ChainLengthMismatch;
    }
    return Error::Ok;
}

inline Error decode_next_frame(ByteSpan stream, std::size_t& consumed, const ParseOptions& options,
                               MessageView& message) {
    consumed = 0;
    if (stream.size() < 28U) {
        return Error::ShortInput;
    }
    const std::uint32_t frame_length = load_be32(stream.data() + 24);
    if (frame_length < 28U) {
        return Error::HeaderLengthInvalid;
    }
    if (options.max_message_bytes != 0U &&
        static_cast<std::size_t>(frame_length) > options.max_message_bytes) {
        return Error::MessageTooLarge;
    }
    if (static_cast<std::size_t>(frame_length) > stream.size()) {
        return Error::ShortInput;
    }
    const Error error = decode_message(stream.subspan(0, frame_length), options, message);
    if (error != Error::Ok) {
        return error;
    }
    consumed = frame_length;
    return Error::Ok;
}

} // namespace ikev2
