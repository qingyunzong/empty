#include "sixlowpan/iphc.hpp"

#include "sixlowpan/nhc.hpp"

#include <cstring>

namespace sixlowpan {
namespace {

constexpr uint8_t kUdpProtocol = 17;
constexpr uint8_t kNoNextHeader = 59;

struct Reader {
    const uint8_t* data;
    std::size_t size;
    std::size_t pos = 0;

    bool need(std::size_t count) const { return pos + count <= size; }
    uint8_t u8() { return data[pos++]; }

    void read16(Ipv6Addr& addr) {
        std::memcpy(addr.b.data(), data + pos, 16);
        pos += 16;
    }
    void read8(uint8_t* dst) {
        std::memcpy(dst, data + pos, 8);
        pos += 8;
    }
};

bool iidEqualsLink(const Ipv6Addr& addr, const LinkAddr& link) {
    Bytes iid = iidFromLink(link);
    for (std::size_t i = 0; i < 8; ++i) {
        if (addr.b[8 + i] != iid[i]) {
            return false;
        }
    }
    return true;
}

bool upperIidZero(const Ipv6Addr& addr) {
    for (std::size_t i = 8; i < 14; ++i) {
        if (addr.b[i] != 0) {
            return false;
        }
    }
    return true;
}

bool isSolicitedNode(const Ipv6Addr& addr) {
    static const uint8_t prefix[13] = {0xFF, 0x02, 0, 0, 0, 0, 0,
                                       0, 0, 0, 0, 0x01, 0xFF};
    return std::memcmp(addr.b.data(), prefix, sizeof(prefix)) == 0;
}

bool isFfxx32(const Ipv6Addr& addr) {
    return addr.b[0] == 0xFF &&
           std::memcmp(addr.b.data() + 2, std::array<uint8_t, 10>{}.data(), 10) == 0;
}

bool isFf02Low8(const Ipv6Addr& addr) {
    // ff02::GG: only the last octet may be non-zero.
    if (addr.b[0] != 0xFF || addr.b[1] != 0x02) {
        return false;
    }
    for (std::size_t i = 2; i < 15; ++i) {
        if (addr.b[i] != 0) {
            return false;
        }
    }
    return true;
}

bool nhcEncodable(const Ipv6Packet& packet) {
    uint8_t current = packet.nextHeader;
    for (const ExtensionHeader& extension : packet.extensions) {
        if (extension.type != current || extension.bytes.empty() ||
            NhcCodec::eidFromNextHeader(current) == 0xFF) {
            return false;
        }
        current = extension.bytes[0];
    }
    return current == kUdpProtocol || current == kNoNextHeader;
}

void writeTf(Bytes& out, int mode, uint8_t trafficClass, uint32_t flowLabel) {
    const uint8_t dscp = static_cast<uint8_t>((trafficClass >> 2) & 0x3F);
    const uint8_t ecn = static_cast<uint8_t>(trafficClass & 0x03);
    switch (mode) {
        case 0:
            out.push_back(static_cast<uint8_t>((dscp << 2) | ecn));
            out.push_back(static_cast<uint8_t>((flowLabel >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((flowLabel >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(flowLabel & 0xFF));
            break;
        case 1:
            out.push_back(static_cast<uint8_t>(ecn << 6));
            out.push_back(static_cast<uint8_t>((flowLabel >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((flowLabel >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(flowLabel & 0xFF));
            break;
        case 2:
            out.push_back(static_cast<uint8_t>((dscp << 2) | ecn));
            break;
        case 3:
            out.push_back(static_cast<uint8_t>(ecn << 6));
            break;
    }
}

int chooseTfMode(uint8_t trafficClass, uint32_t flowLabel) {
    if (flowLabel == 0 && trafficClass == 0) return 3;
    if (flowLabel == 0) return 2;
    if ((trafficClass & 0xFC) == 0) return 1;
    return 0;
}

int chooseHlimMode(uint8_t hopLimit) {
    if (hopLimit == 1) return 1;
    if (hopLimit == 64) return 2;
    if (hopLimit == 255) return 3;
    return 0;
}

int chooseStatelessUnicast(const Ipv6Addr& addr, const LinkAddr& link,
                           Bytes& inlineBytes) {
    inlineBytes.clear();
    if (addr.isUnspecified()) {
        return 0;
    }
    if (addr.isLinkLocal() && iidEqualsLink(addr, link)) {
        return 3;
    }
    if (addr.isLinkLocal() && upperIidZero(addr)) {
        inlineBytes.assign(addr.b.begin() + 14, addr.b.end());
        return 2;
    }
    if (addr.isLinkLocal()) {
        inlineBytes.assign(addr.b.begin() + 8, addr.b.end());
        return 1;
    }
    inlineBytes.assign(addr.b.begin(), addr.b.end());
    return 0;
}

int chooseStatefulUnicastImpl(const Ipv6Addr& addr, const LinkAddr& link,
                              const ContextTable& contexts, int& contextIndex,
                              Bytes& inlineBytes) {
    std::array<uint8_t, 8> prefix{};
    std::memcpy(prefix.data(), addr.b.data(), 8);
    const ContextEntry* entry = contexts.findPrefix(prefix);
    if (entry == nullptr) {
        return -1;
    }
    contextIndex = static_cast<int>(entry - &contexts.slots[0]);
    inlineBytes.clear();
    if (iidEqualsLink(addr, link)) {
        return 3;
    }
    if (upperIidZero(addr)) {
        inlineBytes.assign(addr.b.begin() + 14, addr.b.end());
        return 2;
    }
    inlineBytes.assign(addr.b.begin() + 8, addr.b.end());
    return 1;
}

int chooseStatelessMulticast(const Ipv6Addr& addr, Bytes& inlineBytes) {
    inlineBytes.clear();
    if (isSolicitedNode(addr)) {
        // DAM=01: flags/scope byte + 5 group-ID bytes (48 bits inline).
        inlineBytes.push_back(addr.b[1]);
        inlineBytes.insert(inlineBytes.end(), addr.b.begin() + 11, addr.b.end());
        return 1;
    }
    if (isFfxx32(addr)) {
        // DAM=10: flags/scope byte + 4 group-ID bytes (32 bits inline).
        inlineBytes.push_back(addr.b[1]);
        inlineBytes.insert(inlineBytes.end(), addr.b.begin() + 12, addr.b.end());
        return 2;
    }
    if (isFf02Low8(addr)) {
        // DAM=11: single group-ID byte, ff02::GG.
        inlineBytes.push_back(addr.b[15]);
        return 3;
    }
    // DAM=00: full 128-bit address inline.
    inlineBytes.assign(addr.b.begin(), addr.b.end());
    return 0;
}

int chooseStatefulMulticastImpl(const Ipv6Addr& addr, const ContextTable& contexts,
                                int& contextIndex, Bytes& inlineBytes) {
    // Unicast-prefix-based multicast (RFC 3306 / RFC 3956):
    // ff(flags)(scope) ... RIID at b[4], network prefix at b[5..12],
    // 32-bit group identifier at b[12..15].
    if (addr.b[0] != 0xFF || (addr.b[1] & 0x70) != 0x30) {
        return -1;
    }
    std::array<uint8_t, 8> prefix{};
    for (std::size_t i = 0; i < 8; ++i) {
        prefix[i] = addr.b[5 + i];
    }
    const ContextEntry* entry = contexts.findPrefix(prefix);
    if (entry == nullptr) {
        return -1;
    }
    contextIndex = static_cast<int>(entry - &contexts.slots[0]);
    inlineBytes.clear();
    inlineBytes.push_back(addr.b[1]);
    inlineBytes.push_back(addr.b[4]);
    inlineBytes.insert(inlineBytes.end(), addr.b.begin() + 12, addr.b.end());
    return 0;
}

struct UnicastChoice {
    int sac;
    int am;
    int contextId;
    Bytes inlineBytes;
};

UnicastChoice chooseUnicast(const Ipv6Addr& addr, const LinkAddr& link,
                            const ContextTable& contexts, bool preferStateful) {
    UnicastChoice result{0, 0, 0, {}};
    int statefulContext = -1;
    Bytes statefulInline;
    int statefulAm = addr.isUnspecified()
                         ? -1
                         : chooseStatefulUnicastImpl(addr, link, contexts,
                                                     statefulContext, statefulInline);
    Bytes statelessInline;
    int statelessAm = chooseStatelessUnicast(addr, link, statelessInline);

    if (preferStateful && statefulAm >= 0) {
        result.sac = 1;
        result.am = statefulAm;
        result.contextId = statefulContext;
        result.inlineBytes = std::move(statefulInline);
        return result;
    }
    result.sac = 0;
    result.am = statelessAm;
    result.inlineBytes = std::move(statelessInline);
    return result;
}

struct MulticastChoice {
    int dac;
    int dam;
    int contextId;
    Bytes inlineBytes;
};

MulticastChoice chooseMulticast(const Ipv6Addr& addr,
                                const ContextTable& contexts) {
    MulticastChoice result{0, 0, 0, {}};
    int statefulContext = -1;
    Bytes statefulInline;
    int statefulDam =
        chooseStatefulMulticastImpl(addr, contexts, statefulContext, statefulInline);
    Bytes statelessInline;
    int statelessDam = chooseStatelessMulticast(addr, statelessInline);

    if (statefulDam >= 0 && statefulInline.size() <= statelessInline.size()) {
        result.dac = 1;
        result.dam = statefulDam;
        result.contextId = statefulContext;
        result.inlineBytes = std::move(statefulInline);
    } else {
        result.dac = 0;
        result.dam = statelessDam;
        result.inlineBytes = std::move(statelessInline);
    }
    return result;
}

void appendInline(Bytes& out, const Bytes& inlineBytes) {
    out.insert(out.end(), inlineBytes.begin(), inlineBytes.end());
}

Status decodeUnicast(Reader& reader, int sac, int am, const LinkAddr& link,
                     const ContextTable& contexts, int contextId, Ipv6Addr& addr) {
    addr.b.fill(0);
    if (sac == 0) {
        switch (am) {
            case 0:
                // Full 128-bit address inline. When fewer than 16 bytes remain
                // the source is the unspecified address (::), which SAM=00
                // encodes with zero inline octets.
                if (!reader.need(16)) {
                    return Status::Ok;
                }
                reader.read16(addr);
                return Status::Ok;
            case 1:
                addr.b[0] = 0xFE;
                addr.b[1] = 0x80;
                if (!reader.need(8)) return Status::Malformed;
                reader.read8(addr.b.data() + 8);
                return Status::Ok;
            case 2:
                addr.b[0] = 0xFE;
                addr.b[1] = 0x80;
                if (!reader.need(2)) return Status::Malformed;
                addr.b[14] = reader.u8();
                addr.b[15] = reader.u8();
                return Status::Ok;
            case 3:
                if (link.empty()) {
                    return Status::BadAddressMode;
                }
                addr.b[0] = 0xFE;
                addr.b[1] = 0x80;
                {
                    Bytes iid = iidFromLink(link);
                    std::memcpy(addr.b.data() + 8, iid.data(), 8);
                }
                return Status::Ok;
        }
        return Status::BadAddressMode;
    }

    const ContextEntry& entry = contexts.slots[contextId & 0x0F];
    if (!entry.used) {
        return Status::BadContext;
    }
    std::memcpy(addr.b.data(), entry.prefix.data(), 8);
    switch (am) {
        case 0:
            if (!reader.need(16)) return Status::Malformed;
            reader.read16(addr);
            return Status::Ok;
        case 1:
            if (!reader.need(8)) return Status::Malformed;
            reader.read8(addr.b.data() + 8);
            return Status::Ok;
        case 2:
            if (!reader.need(2)) return Status::Malformed;
            addr.b[14] = reader.u8();
            addr.b[15] = reader.u8();
            return Status::Ok;
        case 3:
            if (link.empty()) {
                return Status::BadAddressMode;
            }
            {
                Bytes iid = iidFromLink(link);
                std::memcpy(addr.b.data() + 8, iid.data(), 8);
            }
            return Status::Ok;
    }
    return Status::BadAddressMode;
}

Status decodeMulticast(Reader& reader, int dac, int dam,
                       const ContextTable& contexts, int contextId,
                       Ipv6Addr& addr) {
    addr.b.fill(0);
    if (dac == 0) {
        switch (dam) {
            case 0:
                if (!reader.need(16)) return Status::Malformed;
                reader.read16(addr);
                return Status::Ok;
            case 1: {
                if (!reader.need(6)) return Status::Malformed;
                const uint8_t flagsScope = reader.u8();
                addr.b[0] = 0xFF;
                addr.b[1] = flagsScope;
                // Five inline group-ID octets occupy b[11..15].
                for (std::size_t i = 0; i < 5; ++i) {
                    addr.b[11 + i] = reader.u8();
                }
                return Status::Ok;
            }
            case 2: {
                if (!reader.need(5)) return Status::Malformed;
                const uint8_t flagsScope = reader.u8();
                addr.b[0] = 0xFF;
                addr.b[1] = flagsScope;
                for (std::size_t i = 12; i < 16; ++i) {
                    addr.b[i] = reader.u8();
                }
                return Status::Ok;
            }
            case 3:
                if (!reader.need(1)) return Status::Malformed;
                addr.b[0] = 0xFF;
                addr.b[1] = 0x02;
                addr.b[15] = reader.u8();
                return Status::Ok;
        }
        return Status::BadAddressMode;
    }

    if (dam != 0) {
        return Status::BadAddressMode;
    }
    const ContextEntry& entry = contexts.slots[contextId & 0x0F];
    if (!entry.used) {
        return Status::BadContext;
    }
    if (!reader.need(6)) return Status::Malformed;
    const uint8_t flagsScope = reader.u8();
    const uint8_t riid = reader.u8();
    addr.b[0] = 0xFF;
    addr.b[1] = flagsScope;
    addr.b[4] = riid;
    std::memcpy(addr.b.data() + 5, entry.prefix.data(), 8);
    // Four inline group-identifier octets occupy b[12..15].
    for (std::size_t i = 0; i < 4; ++i) {
        addr.b[12 + i] = reader.u8();
    }
    return Status::Ok;
}

}  // namespace

Status IphcCodec::encode(const Ipv6Packet& packet, const LinkAddr& srcLink,
                         const LinkAddr& dstLink, const ContextTable& contexts,
                         const IphcEncodeHints& hints, Bytes& out) {
    out.clear();

    const int tfMode = hints.tfMode >= 0 ? hints.tfMode
                                         : chooseTfMode(packet.trafficClass,
                                                        packet.flowLabel);
    const int hlimMode = hints.hlimMode >= 0
                             ? hints.hlimMode
                             : chooseHlimMode(packet.hopLimit);
    if (tfMode < 0 || tfMode > 3 || hlimMode < 0 || hlimMode > 3) {
        return Status::BadAddressMode;
    }
    // TF=01 elides DSCP (traffic class high 6 bits must be zero) but keeps
    // the full flow label; TF=10 elides the flow label; TF=11 elides both.
    if (tfMode == 1 && (packet.trafficClass & 0xFC) != 0)
        return Status::Malformed;
    if (tfMode == 2 && packet.flowLabel != 0) return Status::Malformed;
    if (tfMode == 3 && (packet.flowLabel != 0 || packet.trafficClass != 0))
        return Status::Malformed;
    if (hlimMode == 1 && packet.hopLimit != 1) return Status::Malformed;
    if (hlimMode == 2 && packet.hopLimit != 64) return Status::Malformed;
    if (hlimMode == 3 && packet.hopLimit != 255) return Status::Malformed;

    const bool useNhc = nhcEncodable(packet);

    UnicastChoice srcChoice = chooseUnicast(packet.src, srcLink, contexts, false);
    MulticastChoice dstChoice;
    if (packet.dst.isMulticast()) {
        MulticastChoice automatic = chooseMulticast(packet.dst, contexts);
        dstChoice = automatic;
    } else {
        UnicastChoice dstUnicast =
            chooseUnicast(packet.dst, dstLink, contexts, false);
        dstChoice.dac = dstUnicast.sac;
        dstChoice.dam = dstUnicast.am;
        dstChoice.contextId = dstUnicast.contextId;
        dstChoice.inlineBytes = std::move(dstUnicast.inlineBytes);
    }

    if (hints.sac >= 0 || hints.sam >= 0) {
        srcChoice.sac = hints.sac >= 0 ? hints.sac : srcChoice.sac;
        srcChoice.am = hints.sam >= 0 ? hints.sam : srcChoice.am;
        Bytes availableInline;
        if (srcChoice.sac == 1) {
            int ctx = hints.sci >= 0 ? hints.sci : srcChoice.contextId;
            if (!contexts.slots[ctx & 0x0F].used) return Status::BadContext;
            int available = chooseStatefulUnicastImpl(packet.src, srcLink, contexts,
                                                      ctx, availableInline);
            if (available < 0 || srcChoice.am > available)
                return Status::BadAddressMode;
            srcChoice.contextId = ctx;
        } else {
            int available =
                chooseStatelessUnicast(packet.src, srcLink, availableInline);
            if (srcChoice.am > available) return Status::BadAddressMode;
        }
        srcChoice.inlineBytes.clear();
        switch (srcChoice.am) {
            case 0:
                srcChoice.inlineBytes.assign(packet.src.b.begin(),
                                             packet.src.b.end());
                break;
            case 1:
                srcChoice.inlineBytes.assign(packet.src.b.begin() + 8,
                                             packet.src.b.end());
                break;
            case 2:
                srcChoice.inlineBytes.assign(packet.src.b.begin() + 14,
                                             packet.src.b.end());
                break;
            case 3: break;
        }
    }

    if (hints.dac >= 0 || hints.dam >= 0) {
        dstChoice.dac = hints.dac >= 0 ? hints.dac : dstChoice.dac;
        dstChoice.dam = hints.dam >= 0 ? hints.dam : dstChoice.dam;
        Bytes availableInline;
        if (dstChoice.dac == 1) {
            int ctx = hints.dci >= 0 ? hints.dci : dstChoice.contextId;
            if (!contexts.slots[ctx & 0x0F].used) return Status::BadContext;
            if (packet.dst.isMulticast()) {
                int available = chooseStatefulMulticastImpl(
                    packet.dst, contexts, ctx, availableInline);
                if (available < 0 || dstChoice.dam > available)
                    return Status::BadAddressMode;
            } else {
                int available = chooseStatefulUnicastImpl(
                    packet.dst, dstLink, contexts, ctx, availableInline);
                if (available < 0 || dstChoice.dam > available)
                    return Status::BadAddressMode;
            }
            dstChoice.contextId = ctx;
        } else if (packet.dst.isMulticast()) {
            // Every multicast address supports DAM=00 (full inline); the
            // compressed shapes require the specific address structure.
            bool legal = dstChoice.dam == 0;
            if (!legal) {
                if (dstChoice.dam == 1) {
                    legal = isSolicitedNode(packet.dst);
                } else if (dstChoice.dam == 2) {
                    legal = isFfxx32(packet.dst);
                } else if (dstChoice.dam == 3) {
                    legal = isFf02Low8(packet.dst);
                }
            }
            if (!legal) {
                return Status::BadAddressMode;
            }
        } else {
            int available =
                chooseStatelessUnicast(packet.dst, dstLink, availableInline);
            if (dstChoice.dam > available) return Status::BadAddressMode;
        }
        // Recompute the exact inline bytes for the requested DAM.
        dstChoice.inlineBytes.clear();
        if (packet.dst.isMulticast()) {
            if (dstChoice.dac == 1) {
                if (dstChoice.dam != 0) return Status::BadAddressMode;
                dstChoice.inlineBytes.push_back(packet.dst.b[1]);
                dstChoice.inlineBytes.push_back(packet.dst.b[4]);
                dstChoice.inlineBytes.insert(dstChoice.inlineBytes.end(),
                                             packet.dst.b.begin() + 12,
                                             packet.dst.b.end());
            } else {
                switch (dstChoice.dam) {
                    case 0:
                        dstChoice.inlineBytes.assign(packet.dst.b.begin(),
                                                     packet.dst.b.end());
                        break;
                    case 1:
                        dstChoice.inlineBytes.push_back(packet.dst.b[1]);
                        dstChoice.inlineBytes.insert(
                            dstChoice.inlineBytes.end(),
                            packet.dst.b.begin() + 11, packet.dst.b.end());
                        break;
                    case 2:
                        dstChoice.inlineBytes.push_back(packet.dst.b[1]);
                        dstChoice.inlineBytes.insert(
                            dstChoice.inlineBytes.end(),
                            packet.dst.b.begin() + 12, packet.dst.b.end());
                        break;
                    case 3:
                        dstChoice.inlineBytes.push_back(packet.dst.b[15]);
                        break;
                }
            }
        } else {
            switch (dstChoice.dam) {
                case 0:
                    dstChoice.inlineBytes.assign(packet.dst.b.begin(),
                                                 packet.dst.b.end());
                    break;
                case 1:
                    dstChoice.inlineBytes.assign(packet.dst.b.begin() + 8,
                                                 packet.dst.b.end());
                    break;
                case 2:
                    dstChoice.inlineBytes.assign(packet.dst.b.begin() + 14,
                                                 packet.dst.b.end());
                    break;
                case 3: break;
            }
        }
    }

    if (srcChoice.am == 3 && srcLink.empty() &&
        !(srcChoice.sac == 0 && packet.src.isUnspecified())) {
        return Status::BadAddressMode;
    }
    if (!packet.dst.isMulticast() && dstChoice.dam == 3 && dstLink.empty()) {
        return Status::BadAddressMode;
    }

    const int sci = srcChoice.sac ? (hints.sci >= 0 ? hints.sci
                                                    : srcChoice.contextId)
                                  : (hints.sci >= 0 ? hints.sci : 0);
    const int dci = dstChoice.dac ? (hints.dci >= 0 ? hints.dci
                                                    : dstChoice.contextId)
                                  : (hints.dci >= 0 ? hints.dci : 0);
    const bool cid =
        srcChoice.sac != 0 || dstChoice.dac != 0 || hints.sci >= 0 || hints.dci >= 0;

    const uint8_t byte0 =
        static_cast<uint8_t>(0x60 | ((tfMode & 0x03) << 3) |
                             ((useNhc ? 1 : 0) << 2) | (hlimMode & 0x03));
    const uint8_t byte1 = static_cast<uint8_t>(
        ((cid ? 1 : 0) << 7) | ((srcChoice.sac & 1) << 6) |
        ((srcChoice.am & 0x03) << 4) | ((packet.dst.isMulticast() ? 1 : 0) << 3) |
        ((dstChoice.dac & 1) << 2) | (dstChoice.dam & 0x03));

    out.push_back(byte0);
    out.push_back(byte1);
    if (cid) {
        out.push_back(static_cast<uint8_t>(((sci & 0x0F) << 4) | (dci & 0x0F)));
    }
    writeTf(out, tfMode, packet.trafficClass, packet.flowLabel);
    if (hlimMode == 0) {
        out.push_back(packet.hopLimit);
    }
    if (!useNhc) {
        out.push_back(packet.nextHeader);
    }
    appendInline(out, srcChoice.inlineBytes);
    appendInline(out, dstChoice.inlineBytes);

    if (useNhc) {
        return NhcCodec::encodeChain(packet, hints.elideUdpChecksum, out);
    }

    for (const ExtensionHeader& extension : packet.extensions) {
        out.insert(out.end(), extension.bytes.begin(), extension.bytes.end());
    }
    out.insert(out.end(), packet.payload.begin(), packet.payload.end());
    return Status::Ok;
}

Status IphcCodec::decode(const uint8_t* data, std::size_t length,
                         std::size_t& offset, const LinkAddr& srcLink,
                         const LinkAddr& dstLink, const ContextTable& contexts,
                         Ipv6Packet& packet) {
    Reader reader{data, length, offset};
    if (!reader.need(2) || (reader.data[reader.pos] & 0xE0) != 0x60) {
        return Status::Malformed;
    }
    const uint8_t byte0 = reader.u8();
    const uint8_t byte1 = reader.u8();

    const int tfMode = (byte0 >> 3) & 0x03;
    const bool nhCompressed = (byte0 & 0x04) != 0;
    const int hlimMode = byte0 & 0x03;
    const bool cid = (byte1 & 0x80) != 0;
    const int sac = (byte1 & 0x40) ? 1 : 0;
    const int sam = (byte1 >> 4) & 0x03;
    const bool multicast = (byte1 & 0x08) != 0;
    const int dac = (byte1 & 0x04) ? 1 : 0;
    const int dam = byte1 & 0x03;

    int sci = 0;
    int dci = 0;
    if (cid) {
        if (!reader.need(1)) return Status::Malformed;
        const uint8_t contextByte = reader.u8();
        sci = (contextByte >> 4) & 0x0F;
        dci = contextByte & 0x0F;
    }

    packet.trafficClass = 0;
    packet.flowLabel = 0;
    switch (tfMode) {
        case 0:
            if (!reader.need(4)) return Status::Malformed;
            packet.trafficClass = reader.u8();
            packet.flowLabel = (static_cast<uint32_t>(reader.u8()) << 16) |
                               (static_cast<uint32_t>(reader.u8()) << 8) |
                               reader.u8();
            break;
        case 1:
            if (!reader.need(4)) {
                return Status::Malformed;
            }
            {
                const uint8_t ecnByte = reader.u8();
                packet.trafficClass = static_cast<uint8_t>((ecnByte >> 6) & 0x03);
                packet.flowLabel = (static_cast<uint32_t>(reader.u8()) << 16) |
                                   (static_cast<uint32_t>(reader.u8()) << 8) |
                                   reader.u8();
            }
            break;
        case 2:
            if (!reader.need(1)) return Status::Malformed;
            packet.trafficClass = reader.u8();
            break;
        case 3:
            if (!reader.need(1)) {
                return Status::Malformed;
            }
            {
                const uint8_t ecnByte = reader.u8();
                packet.trafficClass = static_cast<uint8_t>((ecnByte >> 6) & 0x03);
            }
            break;
    }
    packet.flowLabel &= 0x000FFFFF;

    switch (hlimMode) {
        case 0:
            if (!reader.need(1)) return Status::Malformed;
            packet.hopLimit = reader.u8();
            break;
        case 1: packet.hopLimit = 1; break;
        case 2: packet.hopLimit = 64; break;
        case 3: packet.hopLimit = 255; break;
    }

    if (!nhCompressed) {
        if (!reader.need(1)) return Status::Malformed;
        packet.nextHeader = reader.u8();
    }

    Status status = decodeUnicast(reader, sac, sam, srcLink, contexts, sci,
                                  packet.src);
    if (status != Status::Ok) return status;

    if (multicast) {
        status = decodeMulticast(reader, dac, dam, contexts, dci, packet.dst);
    } else {
        status = decodeUnicast(reader, dac, dam, dstLink, contexts, dci,
                               packet.dst);
    }
    if (status != Status::Ok) return status;

    if (nhCompressed) {
        status = NhcCodec::decodeChain(reader.data, reader.size, reader.pos,
                                       packet);
        if (status != Status::Ok) return status;
    } else {
        packet.extensions.clear();
        packet.payload.assign(reader.data + reader.pos, reader.data + reader.size);
        reader.pos = reader.size;
    }

    offset = reader.pos;
    return Status::Ok;
}

}  // namespace
