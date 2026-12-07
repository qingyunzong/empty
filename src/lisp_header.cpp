#include "lisp/lisp_header.hpp"

#include <cstdio>
#include <cstring>

namespace lisp {

uint8_t LispHeader::flags_byte() const {
    uint8_t flags = 0;
    if (n) flags |= kHdrFlagN;
    if (l) flags |= kHdrFlagL;
    if (e) flags |= kHdrFlagE;
    if (v) flags |= kHdrFlagV;
    if (i) flags |= kHdrFlagI;
    flags |= static_cast<uint8_t>(low_flags & 0x07);
    return flags;
}

void LispHeader::set_core_flags(uint8_t flags_byte) {
    n = (flags_byte & kHdrFlagN) != 0;
    l = (flags_byte & kHdrFlagL) != 0;
    e = (flags_byte & kHdrFlagE) != 0;
    v = (flags_byte & kHdrFlagV) != 0;
    i = (flags_byte & kHdrFlagI) != 0;
    low_flags = static_cast<uint8_t>(flags_byte & 0x07);
}

void LispHeader::encode(uint8_t out[kLispHeaderSize]) const {
    out[0] = flags_byte();

    uint32_t middle;
    if (v) {
        // RFC 9302: high 12 bits = Source Map-Version, low 12 = Dest.
        uint32_t src = static_cast<uint32_t>(source_map_version) & kMapVersionMask12;
        uint32_t dst = static_cast<uint32_t>(dest_map_version) & kMapVersionMask12;
        middle = (src << 12) | dst;
    } else {
        middle = nonce & kNonceMask24;
    }

    out[1] = static_cast<uint8_t>((middle >> 16) & 0xFF);
    out[2] = static_cast<uint8_t>((middle >> 8) & 0xFF);
    out[3] = static_cast<uint8_t>(middle & 0xFF);

    uint32_t lsb = locator_status_bits;
    out[4] = static_cast<uint8_t>((lsb >> 24) & 0xFF);
    out[5] = static_cast<uint8_t>((lsb >> 16) & 0xFF);
    out[6] = static_cast<uint8_t>((lsb >> 8) & 0xFF);
    out[7] = static_cast<uint8_t>(lsb & 0xFF);
}

std::array<uint8_t, kLispHeaderSize> LispHeader::bytes() const {
    std::array<uint8_t, kLispHeaderSize> buffer{};
    encode(buffer.data());
    return buffer;
}

LispHeader LispHeader::decode(const uint8_t in[kLispHeaderSize]) {
    LispHeader header;
    header.set_core_flags(in[0]);

    uint32_t middle = (static_cast<uint32_t>(in[1]) << 16) |
                      (static_cast<uint32_t>(in[2]) << 8) |
                      static_cast<uint32_t>(in[3]);

    if (header.v) {
        header.source_map_version = static_cast<uint16_t>((middle >> 12) & kMapVersionMask12);
        header.dest_map_version = static_cast<uint16_t>(middle & kMapVersionMask12);
    } else {
        header.nonce = middle & kNonceMask24;
    }

    header.locator_status_bits = (static_cast<uint32_t>(in[4]) << 24) |
                                  (static_cast<uint32_t>(in[5]) << 16) |
                                  (static_cast<uint32_t>(in[6]) << 8) |
                                  static_cast<uint32_t>(in[7]);
    return header;
}

LispHeader LispHeader::decode(const std::array<uint8_t, kLispHeaderSize>& in) {
    return decode(in.data());
}

void LispHeader::set_status_bit(unsigned ordinal, bool up) {
    if (ordinal >= 32) return;
    uint32_t mask = static_cast<uint32_t>(1) << ordinal;
    if (up) {
        locator_status_bits |= mask;
    } else {
        locator_status_bits &= ~mask;
    }
    if (up) l = true;
}

bool LispHeader::status_bit(unsigned ordinal) const {
    if (ordinal >= 32) return false;
    return (locator_status_bits & (static_cast<uint32_t>(1) << ordinal)) != 0;
}

std::string LispHeader::to_hex() const {
    std::array<uint8_t, kLispHeaderSize> raw = bytes();
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer),
                 "%02x %02x %02x %02x %02x %02x %02x %02x",
                 raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
    return std::string(buffer);
}

LispHeader make_nonce_header(uint32_t nonce, bool echo_request,
                             uint32_t locator_status_bits, bool with_lsb) {
    LispHeader header;
    header.n = true;
    header.e = echo_request;
    header.nonce = nonce & kNonceMask24;
    header.locator_status_bits = locator_status_bits;
    header.l = with_lsb || locator_status_bits != 0;
    return header;
}

LispHeader make_version_header(uint16_t source_version, uint16_t dest_version,
                               uint32_t locator_status_bits, bool with_lsb) {
    LispHeader header;
    header.v = true;
    header.source_map_version = static_cast<uint16_t>(source_version & kMapVersionMask12);
    header.dest_map_version = static_cast<uint16_t>(dest_version & kMapVersionMask12);
    header.locator_status_bits = locator_status_bits;
    header.l = with_lsb || locator_status_bits != 0;
    return header;
}

}  // namespace lisp
