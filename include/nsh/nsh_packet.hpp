#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "nsh/types.hpp"

namespace nsh {

// In-memory representation of a complete NSH packet plus the payload that
// follows it. The object is independent of any wire buffer and owns its data,
// which lets an SF/SFF mutate metadata or path fields before re-encoding.
class NshPacket {
public:
    NshPacket() = default;

    // Build a well-formed packet for the given metadata type. MD Type 1 starts
    // with four zero context headers; MD Type 2 starts with no TLVs.
    static NshPacket make_md1(uint32_t spi, uint8_t service_index,
                              NextProtocol next_protocol = NextProtocol::Ipv4,
                              uint8_t ttl = kMaxTtl);
    static NshPacket make_md2(uint32_t spi, uint8_t service_index,
                              NextProtocol next_protocol = NextProtocol::Ipv4,
                              uint8_t ttl = kMaxTtl);

    // RFC 8300 wire encode/decode. On success encode returns the full frame
    // (NSH followed by payload); decode consumes only the NSH and reports the
    // header byte count so the caller can locate the payload.
    Result<std::vector<uint8_t>> encode() const;
    Status encode_into(std::vector<uint8_t>& output) const;
    static Result<NshPacket> decode(const uint8_t* data, std::size_t size);
    static Result<NshPacket> decode(const std::vector<uint8_t>& data) {
        return decode(data.data(), data.size());
    }
    static Result<std::size_t> decode_header_length(const uint8_t* data, std::size_t size) noexcept;

    // Field validation against the RFC 8300 bit widths and MD Type rules.
    Status validate() const noexcept;

    // Total NSH size in bytes and the value to place in the Length field.
    std::size_t nsh_byte_size() const noexcept;
    uint8_t nsh_length_words() const noexcept;

    // MD Type 1 fixed context headers (four 32-bit words).
    const std::array<uint32_t, 4>& fixed_contexts() const noexcept { return fixed_contexts_; }
    std::array<uint32_t, 4>& fixed_contexts() noexcept { return fixed_contexts_; }
    uint32_t fixed_context(unsigned index) const;
    void set_fixed_context(unsigned index, uint32_t value);

    // MD Type 2 variable-length context headers, kept in wire order.
    const std::vector<ContextTlv>& variable_contexts() const noexcept { return tlvs_; }
    std::vector<ContextTlv>& variable_contexts() noexcept { return tlvs_; }

    // Safe in-path metadata manipulation. Each operation validates the (Class,
    // Type) bounds and recomputes the Base Header Length on the next encode.
    Status insert_tlv(uint16_t metadata_class, uint8_t type, std::vector<uint8_t> payload,
                      bool critical = false);
    Status insert_tlv(const ContextTlv& tlv);
    Status update_tlv(uint16_t metadata_class, uint8_t type, std::vector<uint8_t> payload,
                      bool critical);
    bool delete_tlv(uint16_t metadata_class, uint8_t type) noexcept;
    const ContextTlv* find_tlv(uint16_t metadata_class, uint8_t type) const noexcept;
    ContextTlv* find_tlv(uint16_t metadata_class, uint8_t type) noexcept;

    // RFC 8300 Section 2.5.1: a node MUST reject a packet carrying a critical
    // TLV whose (Class, Type) it does not recognize. recognized_types lists the
    // metadata supported by the local node.
    bool has_unknown_critical(const std::vector<std::pair<uint16_t, uint8_t>>& recognized_types)
        const noexcept;

    // Reclassification (RFC 9015): move the packet onto another service path.
    Status reclassify(uint32_t new_spi, uint8_t new_service_index) noexcept;

    BaseHeader base;
    ServicePathHeader path;
    std::vector<uint8_t> payload;

private:
    std::array<uint32_t, 4> fixed_contexts_{};
    std::vector<ContextTlv> tlvs_;

    Status validate_tlv(const ContextTlv& tlv) const noexcept;
};

}  // namespace nsh
