#include "sixlowpan/nhc.hpp"

#include <cstring>

namespace sixlowpan {
namespace {

constexpr uint8_t kUdpProtocol = 17;
constexpr uint8_t kFragProtocol = 44;
constexpr uint8_t kNoNextHeader = 59;

struct Reader {
    const uint8_t* data;
    std::size_t size;
    std::size_t pos = 0;

    bool available(std::size_t count) const { return pos + count <= size; }
    uint8_t u8() { return data[pos++]; }
    uint16_t u16() {
        uint16_t value = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
        pos += 2;
        return value;
    }
    uint32_t u32() {
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            value = (value << 8) | data[pos++];
        }
        return value;
    }
};

bool isCompressiblePort(uint16_t port) {
    return (port & 0xFFF0) == 0xF0B0;
}

}  // namespace

uint8_t NhcCodec::eidFromNextHeader(uint8_t nextHeader) {
    switch (nextHeader) {
        case 0: return 0;   // Hop-by-Hop Options
        case 43: return 1;  // Routing
        case 44: return 2;  // Fragment
        case 60: return 3;  // Destination Options
        case 41: return 5;  // IPv6
        case 59: return 7;  // No Next Header
        default: return 0xFF;
    }
}

uint8_t NhcCodec::nextHeaderFromEid(uint8_t eid) {
    static const uint8_t table[8] = {0, 43, 44, 60, 0xFF, 41, 0xFF, 59};
    return table[eid & 0x07];
}

Status NhcCodec::encodeChain(const Ipv6Packet& packet, bool elideUdpChecksum,
                             Bytes& out) {
    std::size_t index = 0;
    uint8_t currentNext = packet.nextHeader;

    for (const ExtensionHeader& extension : packet.extensions) {
        if (extension.type != currentNext) {
            return Status::Malformed;
        }
        if (currentNext == kFragProtocol) {
            if (extension.bytes.size() != 8) {
                return Status::BadLength;
            }
            const uint32_t identification =
                (static_cast<uint32_t>(extension.bytes[4]) << 24) |
                (static_cast<uint32_t>(extension.bytes[5]) << 16) |
                (static_cast<uint32_t>(extension.bytes[6]) << 8) |
                extension.bytes[7];
            const uint16_t fragInfo =
                static_cast<uint16_t>((extension.bytes[2] << 8) | extension.bytes[3]);
            const bool shortId = identification <= 0xFF;
            // 1110010N with N = 1 (the next header is always NHC-encoded).
            out.push_back(0xE2 | 0x01);
            // L=1: 13-bit offset + M flag, then a 1-byte identification.
            out.push_back(shortId ? static_cast<uint8_t>(0x80 | (fragInfo >> 8))
                                  : static_cast<uint8_t>(fragInfo >> 8));
            out.push_back(static_cast<uint8_t>(fragInfo & 0xFF));
            if (shortId) {
                out.push_back(static_cast<uint8_t>(identification));
            } else {
                for (int i = 3; i >= 0; --i) {
                    out.push_back(static_cast<uint8_t>((identification >> (8 * i)) & 0xFF));
                }
            }
        } else {
            const uint8_t eid = eidFromNextHeader(currentNext);
            if (eid == 0xFF) {
                return Status::Unsupported;
            }
            if (extension.bytes.size() < 2) {
                return Status::BadLength;
            }
            // NH=1: another NHC header follows.
            out.push_back(static_cast<uint8_t>(0xE0 | (eid << 1) | 0x01));
            // Hdr Ext Len is one less than the number of 8-octet units.
            if ((extension.bytes.size() % 8) != 0) {
                return Status::BadLength;
            }
            out.push_back(static_cast<uint8_t>(extension.bytes.size() / 8 - 1));
            out.insert(out.end(), extension.bytes.begin() + 2, extension.bytes.end());
        }
        currentNext = extension.bytes.empty() ? 0 : extension.bytes[0];
        ++index;
    }

    if (currentNext == kUdpProtocol) {
        if (packet.payload.size() < 8) {
            return Status::BadLength;
        }
        const uint16_t srcPort =
            static_cast<uint16_t>((packet.payload[0] << 8) | packet.payload[1]);
        const uint16_t dstPort =
            static_cast<uint16_t>((packet.payload[2] << 8) | packet.payload[3]);
        const uint16_t checksum =
            static_cast<uint16_t>((packet.payload[6] << 8) | packet.payload[7]);

        uint8_t portMode = 0;  // both 16-bit ports carried inline
        const bool srcCompressed = isCompressiblePort(srcPort);
        const bool dstCompressed = isCompressiblePort(dstPort);
        if (srcCompressed) {
            portMode |= 0x02;
        }
        if (dstCompressed) {
            portMode |= 0x01;
        }
        const bool c = elideUdpChecksum;
        out.push_back(static_cast<uint8_t>(0xF0 | (c ? 0x04 : 0x00) | portMode));

        if (!srcCompressed) {
            out.push_back(packet.payload[0]);
            out.push_back(packet.payload[1]);
        } else {
            out.push_back(static_cast<uint8_t>(srcPort & 0x0F));
        }
        if (!dstCompressed) {
            out.push_back(packet.payload[2]);
            out.push_back(packet.payload[3]);
        } else {
            out.push_back(static_cast<uint8_t>(dstPort & 0x0F));
        }
        out.push_back(packet.payload[4]);  // length high
        out.push_back(packet.payload[5]);  // length low
        if (!c) {
            out.push_back(packet.payload[6]);
            out.push_back(packet.payload[7]);
        } else if (checksum != 0) {
            return Status::Malformed;
        }
        out.insert(out.end(), packet.payload.begin() + 8, packet.payload.end());
        return Status::Ok;
    }

    if (currentNext == kNoNextHeader) {
        out.push_back(0xEF);  // EID 6, NH=1
        out.insert(out.end(), packet.payload.begin(), packet.payload.end());
        return Status::Ok;
    }

    return Status::Unsupported;
}

Status NhcCodec::decodeChain(const uint8_t* data, std::size_t length,
                             std::size_t& offset, Ipv6Packet& packet) {
    Reader reader{data, length, offset};
    packet.extensions.clear();
    packet.payload.clear();

    auto patchLastNextHeader = [&packet](uint8_t nextHeader) {
        if (!packet.extensions.empty()) {
            packet.extensions.back().bytes[0] = nextHeader;
        }
    };

    while (true) {
        if (!reader.available(1)) {
            return Status::Malformed;
        }
        const uint8_t dispatch = reader.u8();

        if ((dispatch & 0xF8) == 0xF0) {
            // UDP NHC: 11110 C PP.
            const bool checksumElided = (dispatch & 0x04) != 0;
            const uint8_t portMode = dispatch & 0x03;
            const bool srcCompressed = (portMode & 0x02) != 0;
            const bool dstCompressed = (portMode & 0x01) != 0;

            Bytes udpHeader(8, 0);
            if (srcCompressed) {
                if (!reader.available(1)) return Status::Malformed;
                const uint8_t nibble = reader.u8();
                udpHeader[0] = 0xF0;
                udpHeader[1] = static_cast<uint8_t>(0xB0 | (nibble & 0x0F));
            } else {
                if (!reader.available(2)) return Status::Malformed;
                udpHeader[0] = reader.u8();
                udpHeader[1] = reader.u8();
            }
            if (dstCompressed) {
                if (!reader.available(1)) return Status::Malformed;
                const uint8_t nibble = reader.u8();
                udpHeader[2] = 0xF0;
                udpHeader[3] = static_cast<uint8_t>(0xB0 | (nibble & 0x0F));
            } else {
                if (!reader.available(2)) return Status::Malformed;
                udpHeader[2] = reader.u8();
                udpHeader[3] = reader.u8();
            }
            if (!reader.available(2)) return Status::Malformed;
            udpHeader[4] = reader.u8();
            udpHeader[5] = reader.u8();
            if (checksumElided) {
                udpHeader[6] = 0;
                udpHeader[7] = 0;
            } else {
                if (!reader.available(2)) return Status::Malformed;
                udpHeader[6] = reader.u8();
                udpHeader[7] = reader.u8();
            }

            patchLastNextHeader(kUdpProtocol);
            if (packet.extensions.empty()) {
                packet.nextHeader = kUdpProtocol;
            }
            packet.payload = std::move(udpHeader);
            packet.payload.insert(packet.payload.end(), data + reader.pos, data + length);
            reader.pos = length;
            offset = reader.pos;
            return Status::Ok;
        }

        if ((dispatch & 0xF0) != 0xE0) {
            return Status::Malformed;
        }

        const uint8_t eid = (dispatch >> 1) & 0x07;
        const bool nhCompressed = (dispatch & 0x01) != 0;

        if (eid == 7) {
            // No Next Header.
            patchLastNextHeader(kNoNextHeader);
            if (packet.extensions.empty()) {
                packet.nextHeader = kNoNextHeader;
            }
            packet.payload.assign(data + reader.pos, data + length);
            reader.pos = length;
            offset = reader.pos;
            return Status::Ok;
        }

        const uint8_t nextHeaderType = nextHeaderFromEid(eid);
        if (eid == 4 || eid == 6 || nextHeaderType == 0xFF) {
            return Status::Unsupported;
        }

        if ((dispatch & 0xFE) == 0xE2) {
            // Fragment Header NHC (RFC 6282 section 4.3).
            if (!reader.available(2)) return Status::Malformed;
            const uint8_t first = reader.u8();
            const uint8_t second = reader.u8();
            const bool shortId = (first & 0x80) != 0;
            ExtensionHeader extension;
            extension.type = kFragProtocol;
            extension.bytes.resize(8, 0);
            // bytes[0] (next header) and bytes[1] (reserved) are filled in
            // after the following header is decoded.
            extension.bytes[2] = static_cast<uint8_t>((first & 0x7F));
            extension.bytes[3] = second;
            if (shortId) {
                if (!reader.available(1)) return Status::Malformed;
                const uint8_t identification = reader.u8();
                extension.bytes[4] = 0;
                extension.bytes[5] = 0;
                extension.bytes[6] = 0;
                extension.bytes[7] = identification;
            } else {
                if (!reader.available(4)) return Status::Malformed;
                for (std::size_t i = 4; i < 8; ++i) {
                    extension.bytes[i] = reader.u8();
                }
            }
            packet.extensions.push_back(std::move(extension));
            if (!nhCompressed) {
                return Status::Malformed;
            }
            if (packet.extensions.size() == 1) {
                packet.nextHeader = kFragProtocol;
            }
            // Patched when the following NHC header is decoded.
            continue;
        }

        // Generic IPv6 extension header.
        if (!reader.available(1)) return Status::Malformed;
        const uint8_t len8 = reader.u8();
        const std::size_t totalLength = static_cast<std::size_t>(len8 + 1) * 8;
        if (!reader.available(totalLength - 2)) return Status::Malformed;
        ExtensionHeader extension;
        extension.type = nextHeaderType;
        extension.bytes.resize(totalLength, 0);
        // Next Header octet is patched once the following NHC header is known.
        extension.bytes[1] = len8;
        std::memcpy(extension.bytes.data() + 2, data + reader.pos, totalLength - 2);
        reader.pos += totalLength - 2;
        packet.extensions.push_back(std::move(extension));
        if (!nhCompressed) {
            if (!reader.available(1)) return Status::Malformed;
            const uint8_t inlineNext = reader.u8();
            patchLastNextHeader(inlineNext);
            if (packet.extensions.size() == 1) {
                packet.nextHeader = nextHeaderType;
            } else {
                packet.nextHeader = inlineNext;
            }
            packet.payload.assign(data + reader.pos, data + length);
            reader.pos = length;
            offset = reader.pos;
            return Status::Ok;
        }
        // nhCompressed == 1: the next loop iteration identifies the header and
        // patches this extension's Next Header octet.
        if (packet.extensions.size() == 1) {
            packet.nextHeader = nextHeaderType;
        }
    }
}

}  // namespace sixlowpan
