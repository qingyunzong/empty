#include "nsh/nsh_packet.hpp"

#include <algorithm>
#include <cstring>

#include "nsh/endian.hpp"

namespace nsh {

namespace {

using detail::get_u16;
using detail::get_u24;
using detail::get_u32;
using detail::get_u8;
using detail::put_u16;
using detail::put_u24;
using detail::put_u32;

constexpr std::size_t kMd1ContextBytes = 16;
constexpr std::size_t kTlvHeaderBytes = 4;

uint8_t md_type_value(MdType type) noexcept { return static_cast<uint8_t>(type); }

}  // namespace

const char* error_name(NshError error) noexcept {
    switch (error) {
        case NshError::Ok: return "Ok";
        case NshError::BufferTooSmall: return "BufferTooSmall";
        case NshError::Truncated: return "Truncated";
        case NshError::UnsupportedVersion: return "UnsupportedVersion";
        case NshError::UnsupportedMdType: return "UnsupportedMdType";
        case NshError::InvalidLength: return "InvalidLength";
        case NshError::InvalidField: return "InvalidField";
        case NshError::TlvPayloadTooLarge: return "TlvPayloadTooLarge";
        case NshError::CriticalUnknownMetadata: return "CriticalUnknownMetadata";
        case NshError::TtlExpired: return "TtlExpired";
        case NshError::ServiceIndexExpired: return "ServiceIndexExpired";
        case NshError::NoForwardingEntry: return "NoForwardingEntry";
        case NshError::ChainEnd: return "ChainEnd";
    }
    return "Unknown";
}

NshPacket NshPacket::make_md1(uint32_t spi, uint8_t service_index, NextProtocol next_protocol,
                              uint8_t ttl) {
    NshPacket packet;
    packet.base.md_type = MdType::FixedLength;
    packet.base.next_protocol = next_protocol;
    packet.base.ttl = ttl;
    packet.path.spi = spi;
    packet.path.service_index = service_index;
    return packet;
}

NshPacket NshPacket::make_md2(uint32_t spi, uint8_t service_index, NextProtocol next_protocol,
                              uint8_t ttl) {
    NshPacket packet;
    packet.base.md_type = MdType::VariableLength;
    packet.base.next_protocol = next_protocol;
    packet.base.ttl = ttl;
    packet.path.spi = spi;
    packet.path.service_index = service_index;
    return packet;
}

std::size_t NshPacket::nsh_byte_size() const noexcept {
    std::size_t size = kBaseHeaderBytes + kPathHeaderBytes;
    if (base.md_type == MdType::FixedLength) {
        size += kMd1ContextBytes;
    } else if (base.md_type == MdType::VariableLength) {
        for (const ContextTlv& tlv : tlvs_) {
            size += tlv.total_size();
        }
    }
    return size;
}

uint8_t NshPacket::nsh_length_words() const noexcept {
    return static_cast<uint8_t>(nsh_byte_size() / 4u);
}

Status NshPacket::validate_tlv(const ContextTlv& tlv) const noexcept {
    if (tlv.type > kMaxTlvType) {
        return NshError::InvalidField;
    }
    if (tlv.payload.size() > kMaxTlvPayloadBytes) {
        return NshError::TlvPayloadTooLarge;
    }
    return {};
}

Status NshPacket::validate() const noexcept {
    if (base.version != kVersion) {
        return NshError::UnsupportedVersion;
    }
    if (base.ttl > kMaxTtl || base.length_words > kMaxLengthWords) {
        return NshError::InvalidField;
    }
    if (md_type_value(base.md_type) > kMaxMdType || base.md_type == MdType::Reserved) {
        return NshError::UnsupportedMdType;
    }
    if (path.spi > kMaxSpi || path.service_index > kMaxSi) {
        return NshError::InvalidField;
    }
    if (base.md_type == MdType::FixedLength) {
        if (nsh_length_words() != 0x6) {
            return NshError::InvalidLength;
        }
    } else {
        if (nsh_length_words() < 0x2) {
            return NshError::InvalidLength;
        }
        for (const ContextTlv& tlv : tlvs_) {
            Status tlv_status = validate_tlv(tlv);
            if (!tlv_status) {
                return tlv_status.error();
            }
        }
    }
    if (nsh_byte_size() > static_cast<std::size_t>(kMaxLengthWords) * 4u) {
        return NshError::InvalidLength;
    }
    return {};
}

Status NshPacket::encode_into(std::vector<uint8_t>& output) const {
    Status validation = validate();
    if (!validation) {
        return validation.error();
    }

    const std::size_t header_size = nsh_byte_size();
    output.clear();
    output.resize(header_size + payload.size());
    uint8_t* cursor = output.data();

    // Base Header (RFC 8300 Section 2.2):
    // byte 0: Ver(2) | OAM(1) | U(1) | TTL[5:2]
    // byte 1: TTL[1:0] | Length(6)
    const uint8_t ttl = static_cast<uint8_t>(base.ttl & kMaxTtl);
    const uint8_t length = nsh_length_words();
    cursor[0] = static_cast<uint8_t>((kVersion << 6) | ((base.oam ? 1u : 0u) << 5) |
                                     ((base.unassigned ? 1u : 0u) << 4) | (ttl >> 2));
    cursor[1] = static_cast<uint8_t>(((ttl & 0x3u) << 6) | (length & kMaxLengthWords));
    cursor[2] = md_type_value(base.md_type);
    cursor[3] = static_cast<uint8_t>(base.next_protocol);
    cursor += kBaseHeaderBytes;

    // Service Path Header (Section 2.3): SPI(24) | SI(8).
    put_u24(cursor, path.spi & kMaxSpi);
    cursor[3] = path.service_index;
    cursor += kPathHeaderBytes;

    if (base.md_type == MdType::FixedLength) {
        for (uint32_t word : fixed_contexts_) {
            put_u32(cursor, word);
            cursor += 4;
        }
    } else {
        for (const ContextTlv& tlv : tlvs_) {
            // Metadata Class(16) | Type(7) | C(1) | RRR(3) | Length(5).
            put_u16(cursor, tlv.metadata_class);
            cursor[2] = static_cast<uint8_t>((static_cast<uint8_t>(tlv.type & kMaxTlvType) << 1) |
                                             (tlv.critical ? 0x1u : 0x0u));
            cursor[3] = static_cast<uint8_t>(tlv.payload.size() & kMaxTlvPayloadBytes);
            cursor += kTlvHeaderBytes;

            if (!tlv.payload.empty()) {
                std::memcpy(cursor, tlv.payload.data(), tlv.payload.size());
                const std::size_t padded = tlv.padded_size();
                for (std::size_t pad = tlv.payload.size(); pad < padded; ++pad) {
                    cursor[pad] = 0;
                }
                cursor += padded;
            }
        }
    }

    if (!payload.empty()) {
        std::memcpy(cursor, payload.data(), payload.size());
    }
    return {};
}

Result<std::vector<uint8_t>> NshPacket::encode() const {
    std::vector<uint8_t> wire;
    Status status = encode_into(wire);
    if (!status) {
        return status.error();
    }
    return wire;
}

Result<std::size_t> NshPacket::decode_header_length(const uint8_t* data, std::size_t size) noexcept {
    if (data == nullptr || size < kBaseHeaderBytes) {
        return NshError::Truncated;
    }
    const uint8_t length_words = static_cast<uint8_t>(data[1] & kMaxLengthWords);
    const std::size_t header_bytes = static_cast<std::size_t>(length_words) * 4u;
    if (header_bytes < kBaseHeaderBytes + kPathHeaderBytes || header_bytes > size) {
        return NshError::InvalidLength;
    }
    return header_bytes;
}

Result<NshPacket> NshPacket::decode(const uint8_t* data, std::size_t size) {
    Result<std::size_t> header_length = decode_header_length(data, size);
    if (!header_length) {
        return header_length.error();
    }
    const std::size_t header_bytes = header_length.value();

    NshPacket packet;
    packet.base.version = static_cast<uint8_t>((data[0] >> 6) & 0x3u);
    if (packet.base.version != kVersion) {
        return NshError::UnsupportedVersion;
    }
    packet.base.oam = ((data[0] >> 5) & 0x1u) != 0;
    packet.base.unassigned = ((data[0] >> 4) & 0x1u) != 0;
    packet.base.ttl = static_cast<uint8_t>(((data[0] & 0x0Fu) << 2) | ((data[1] >> 6) & 0x3u));
    packet.base.length_words = static_cast<uint8_t>(data[1] & kMaxLengthWords);
    packet.base.md_type = static_cast<MdType>(data[2] & 0x0Fu);
    packet.base.next_protocol = static_cast<NextProtocol>(data[3]);

    const uint8_t* path_ptr = data + kBaseHeaderBytes;
    packet.path.spi = get_u24(path_ptr);
    packet.path.service_index = get_u8(path_ptr + 3);

    const uint8_t* cursor = data + kBaseHeaderBytes + kPathHeaderBytes;
    const uint8_t* header_end = data + header_bytes;

    if (packet.base.md_type == MdType::FixedLength) {
        if (packet.base.length_words != 0x6 ||
            header_end - cursor < static_cast<std::ptrdiff_t>(kMd1ContextBytes)) {
            return NshError::InvalidLength;
        }
        for (uint32_t& word : packet.fixed_contexts_) {
            word = get_u32(cursor);
            cursor += 4;
        }
    } else if (packet.base.md_type == MdType::VariableLength) {
        while (cursor < header_end) {
            if (header_end - cursor < static_cast<std::ptrdiff_t>(kTlvHeaderBytes)) {
                return NshError::Truncated;
            }
            ContextTlv tlv;
            tlv.metadata_class = get_u16(cursor);
            tlv.type = static_cast<uint8_t>((cursor[2] >> 1) & kMaxTlvType);
            tlv.critical = (cursor[2] & 0x1u) != 0;
            const uint8_t payload_length =
                static_cast<uint8_t>(cursor[3] & kMaxTlvPayloadBytes);
            cursor += kTlvHeaderBytes;

            const std::size_t padded_length =
                (static_cast<std::size_t>(payload_length) + 3u) & ~std::size_t{3u};
            if (padded_length > static_cast<std::size_t>(header_end - cursor)) {
                return NshError::Truncated;
            }
            tlv.payload.assign(cursor, cursor + payload_length);
            cursor += padded_length;
            packet.variable_contexts().push_back(std::move(tlv));
        }
    } else {
        return NshError::UnsupportedMdType;
    }

    if (cursor != header_end) {
        return NshError::InvalidLength;
    }
    if (size > header_bytes) {
        packet.payload.assign(header_end, data + size);
    }

    Status validation = packet.validate();
    if (!validation) {
        return validation.error();
    }
    return packet;
}

uint32_t NshPacket::fixed_context(unsigned index) const {
    if (index >= fixed_contexts_.size()) {
        return 0;
    }
    return fixed_contexts_[index];
}

void NshPacket::set_fixed_context(unsigned index, uint32_t value) {
    if (index < fixed_contexts_.size()) {
        fixed_contexts_[index] = value;
    }
}

Status NshPacket::insert_tlv(const ContextTlv& tlv) {
    if (base.md_type != MdType::VariableLength) {
        return NshError::UnsupportedMdType;
    }
    Status tlv_status = validate_tlv(tlv);
    if (!tlv_status) {
        return tlv_status.error();
    }
    if (find_tlv(tlv.metadata_class, tlv.type) != nullptr) {
        return NshError::InvalidField;
    }
    if (nsh_byte_size() + tlv.total_size() >
        static_cast<std::size_t>(kMaxLengthWords) * 4u) {
        return NshError::InvalidLength;
    }
    tlvs_.push_back(tlv);
    return {};
}

Status NshPacket::insert_tlv(uint16_t metadata_class, uint8_t type,
                             std::vector<uint8_t> tlv_payload, bool critical) {
    ContextTlv tlv;
    tlv.metadata_class = metadata_class;
    tlv.type = type;
    tlv.critical = critical;
    tlv.payload = std::move(tlv_payload);
    return insert_tlv(tlv);
}

Status NshPacket::update_tlv(uint16_t metadata_class, uint8_t type,
                             std::vector<uint8_t> tlv_payload, bool critical) {
    if (base.md_type != MdType::VariableLength) {
        return NshError::UnsupportedMdType;
    }
    if (tlv_payload.size() > kMaxTlvPayloadBytes) {
        return NshError::TlvPayloadTooLarge;
    }
    ContextTlv* existing = find_tlv(metadata_class, type);
    if (existing == nullptr) {
        return insert_tlv(metadata_class, type, std::move(tlv_payload), critical);
    }

    const std::size_t old_size = existing->total_size();
    ContextTlv replacement;
    replacement.metadata_class = metadata_class;
    replacement.type = type;
    replacement.critical = critical;
    replacement.payload = std::move(tlv_payload);
    if (nsh_byte_size() - old_size + replacement.total_size() >
        static_cast<std::size_t>(kMaxLengthWords) * 4u) {
        return NshError::InvalidLength;
    }
    *existing = std::move(replacement);
    return {};
}

bool NshPacket::delete_tlv(uint16_t metadata_class, uint8_t type) noexcept {
    const auto original_size = tlvs_.size();
    tlvs_.erase(std::remove_if(tlvs_.begin(), tlvs_.end(),
                               [metadata_class, type](const ContextTlv& tlv) {
                                   return tlv.metadata_class == metadata_class && tlv.type == type;
                               }),
                tlvs_.end());
    return tlvs_.size() != original_size;
}

const ContextTlv* NshPacket::find_tlv(uint16_t metadata_class, uint8_t type) const noexcept {
    for (const ContextTlv& tlv : tlvs_) {
        if (tlv.metadata_class == metadata_class && tlv.type == type) {
            return &tlv;
        }
    }
    return nullptr;
}

ContextTlv* NshPacket::find_tlv(uint16_t metadata_class, uint8_t type) noexcept {
    for (ContextTlv& tlv : tlvs_) {
        if (tlv.metadata_class == metadata_class && tlv.type == type) {
            return &tlv;
        }
    }
    return nullptr;
}

bool NshPacket::has_unknown_critical(
    const std::vector<std::pair<uint16_t, uint8_t>>& recognized_types) const noexcept {
    for (const ContextTlv& tlv : tlvs_) {
        if (!tlv.critical) {
            continue;
        }
        const bool recognized =
            std::any_of(recognized_types.begin(), recognized_types.end(),
                        [&](const std::pair<uint16_t, uint8_t>& known) {
                            return known.first == tlv.metadata_class && known.second == tlv.type;
                        });
        if (!recognized) {
            return true;
        }
    }
    return false;
}

Status NshPacket::reclassify(uint32_t new_spi, uint8_t new_service_index) noexcept {
    if (new_spi > kMaxSpi || new_service_index == 0 || new_service_index > kMaxSi) {
        return NshError::InvalidField;
    }
    path.spi = new_spi;
    path.service_index = new_service_index;
    return {};
}

}  // namespace nsh
