// SPDX-License-Identifier: MIT
//
// Unit tests for the mrt_audit read-only validator. A small big-endian buffer
// builder constructs well-formed snapshots and targeted corruptions covering
// every documented Error code and the three headline attack classes.
#include "mrt_audit/mrt_audit.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;

void put_u8(Bytes& b, std::uint8_t v) { b.push_back(v); }

void put_u16(Bytes& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void put_u32(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 24));
    b.push_back(static_cast<std::uint8_t>(v >> 16));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void put_bytes(Bytes& b, std::size_t n, std::uint8_t fill = 0) {
    b.insert(b.end(), n, fill);
}

// Emit a 12-byte MRT common header for a payload already appended to body.
void put_header(Bytes& out, std::uint16_t type, std::uint16_t subtype,
                const Bytes& body) {
    put_u32(out, 1u);          // timestamp
    put_u16(out, type);
    put_u16(out, subtype);
    put_u32(out, static_cast<std::uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
}

Bytes make_peer_table(std::uint32_t peer_count) {
    Bytes body;
    put_u32(body, 0x0A000001u); // collector BGP ID
    put_u16(body, 0);           // view name length
    put_u32(body, peer_count);
    for (std::uint32_t i = 0; i < peer_count; ++i) {
        put_u8(body, 0x00u);    // 16-bit AS flag clear, IPv4
        put_u32(body, 0x0A000002u + i); // peer BGP ID
        put_u32(body, 0xC0A80001u + i); // peer IPv4
    }
    Bytes record;
    put_header(record, 13, 1, body);
    return record;
}

// One minimal valid BGP path attribute: ORIGIN (type 1), value IGP (0).
Bytes make_origin_attribute() {
    Bytes attr;
    put_u8(attr, 0x40u); // flags: transitive
    put_u8(attr, 1u);    // type ORIGIN
    put_u8(attr, 1u);    // length
    put_u8(attr, 0u);    // IGP
    return attr;
}

// Build one RIB IPv4 unicast record (subtype 2). peer_index/attr_length may be
// forced to create corruptions.
Bytes make_rib_v4(std::uint16_t peer_index, const Bytes& attributes,
                  std::uint16_t forced_attr_length /*0 = use real size*/) {
    Bytes body;
    put_u32(body, 42u); // sequence number
    put_u8(body, 24u);  // /24 prefix
    put_bytes(body, 3); // 3 prefix bytes
    put_u16(body, 1u);  // entry count
    put_u16(body, peer_index);
    put_u32(body, 7u);  // originated timestamp
    const std::uint16_t attr_len =
        forced_attr_length != 0 ? forced_attr_length
                                : static_cast<std::uint16_t>(attributes.size());
    put_u16(body, attr_len);
    body.insert(body.end(), attributes.begin(), attributes.end());
    Bytes record;
    put_header(record, 13, 2, body);
    return record;
}

int g_failures = 0;
int g_checks = 0;

void expect_error(std::string_view name, const Bytes& input,
                  mrt_audit::Error expected) {
    ++g_checks;
    const mrt_audit::Result r = mrt_audit::validate(input.data(), input.size());
    if (r.ok() || r.error != expected) {
        ++g_failures;
        std::printf("FAIL %s: expected error %d, got %d (%s)\n", name.data(),
                    static_cast<int>(expected), static_cast<int>(r.error),
                    mrt_audit::error_name(r.error).data());
    } else {
        std::printf("ok   %s -> %s @offset=%zu\n", name.data(),
                    mrt_audit::error_name(r.error).data(), r.offset);
    }
}

void expect_ok(std::string_view name, const Bytes& input) {
    ++g_checks;
    const mrt_audit::Result r = mrt_audit::validate(input.data(), input.size());
    if (!r.ok()) {
        ++g_failures;
        std::printf("FAIL %s: unexpected error %s @offset=%zu\n", name.data(),
                    mrt_audit::error_name(r.error).data(), r.offset);
    } else {
        std::printf("ok   %s: entries=%llu attrs=%llu\n", name.data(),
                    static_cast<unsigned long long>(r.stats.rib_entries),
                    static_cast<unsigned long long>(r.stats.path_attributes));
    }
}

} // namespace

int main() {
    // --- Baseline valid snapshot -------------------------------------------
    {
        Bytes snap = make_peer_table(2);
        Bytes rib = make_rib_v4(1, make_origin_attribute(), 0);
        snap.insert(snap.end(), rib.begin(), rib.end());
        expect_ok("valid peer table + RIB entry", snap);
    }

    // --- Empty / truncated common header -----------------------------------
    expect_ok("empty buffer is valid", Bytes{});
    {
        Bytes short_header(11, 0);
        expect_error("common header truncated", short_header,
                     mrt_audit::Error::CommonHeaderTruncated);
    }
    {
        Bytes h;
        put_u32(h, 1u);
        put_u16(h, 13u);
        put_u16(h, 2u);
        put_u32(h, 100u); // claims 100 payload bytes
        expect_error("record length out of bounds", h,
                     mrt_audit::Error::RecordLengthOutOfBounds);
    }

    // --- Attack class 1: ET subtype missing its 4-byte field ---------------
    {
        // TABLE_DUMP_V2 RIB_IPV4_UNICAST_ET (subtype 11), empty body.
        Bytes body;
        Bytes record;
        put_header(record, 13, 11, body);
        expect_error("TDv2 ET missing microsecond field", record,
                     mrt_audit::Error::ExtendedTimestampMissing);
    }
    {
        // BGP4MP_ET (type 16, subtype 10), body of 3 bytes only.
        Bytes body(3, 0);
        Bytes record;
        put_header(record, 16, 10, body);
        expect_error("BGP4MP_ET missing microsecond field", record,
                     mrt_audit::Error::ExtendedTimestampMissing);
    }
    {
        // ET record with a full microsecond field but truncated RIB body.
        Bytes body;
        put_u32(body, 123u); // microseconds present
        Bytes record;
        put_header(record, 13, 11, body);
        expect_error("ET present but RIB sequence truncated", record,
                     mrt_audit::Error::RibEntryTruncated);
    }

    // --- Attack class 2: peer index binding --------------------------------
    {
        Bytes snap = make_peer_table(1); // only peer 0 exists
        Bytes rib = make_rib_v4(1, make_origin_attribute(), 0); // peer 1 bad
        snap.insert(snap.end(), rib.begin(), rib.end());
        expect_error("peer index out of bounds", snap,
                     mrt_audit::Error::PeerIndexOutOfBounds);
    }
    {
        // RIB before any peer table: every index is unbound.
        Bytes rib = make_rib_v4(0, make_origin_attribute(), 0);
        expect_error("rib without peer table", rib,
                     mrt_audit::Error::PeerIndexOutOfBounds);
    }

    // --- Attack class 3: attribute total length overflows record tail ------
    {
        Bytes snap = make_peer_table(1);
        // Claim 600 attribute bytes while supplying a tiny valid payload.
        Bytes rib = make_rib_v4(0, make_origin_attribute(), 600);
        snap.insert(snap.end(), rib.begin(), rib.end());
        expect_error("attribute length overflows record", snap,
                     mrt_audit::Error::PathAttributeLengthOverflow);
    }
    {
        // Inner attribute TLV itself claims more bytes than the blob holds.
        Bytes snap = make_peer_table(1);
        Bytes attr;
        put_u8(attr, 0x40u);
        put_u8(attr, 1u);
        put_u8(attr, 50u); // claims 50 value bytes
        put_u8(attr, 0u);  // only 1 supplied
        Bytes rib = make_rib_v4(0, attr, 0);
        snap.insert(snap.end(), rib.begin(), rib.end());
        expect_error("inner TLV truncated", snap,
                     mrt_audit::Error::PathAttributeLengthOverflow);
    }
    {
        // Trailing bytes after a closed attribute block.
        Bytes snap = make_peer_table(1);
        Bytes attr = make_origin_attribute();
        put_u8(attr, 0xAAu); // one stray byte
        Bytes rib = make_rib_v4(0, attr, 0);
        snap.insert(snap.end(), rib.begin(), rib.end());
        expect_error("attribute block stray byte truncated", snap,
                     mrt_audit::Error::PathAttributeTruncated);
    }

    // --- Peer table structural checks --------------------------------------
    {
        Bytes body;
        put_u32(body, 1u);
        put_u16(body, 0);
        put_u32(body, 1u); // one peer
        put_u8(body, 0x80u); // reserved bit set
        Bytes record;
        put_header(record, 13, 1, body);
        expect_error("peer type reserved bits", record,
                     mrt_audit::Error::PeerTypeReservedBits);
    }
    {
        Bytes body;
        put_u32(body, 1u);
        put_u16(body, 0);
        put_u32(body, 1u);
        put_u8(body, 0x00u);
        // missing BGP ID + IP
        Bytes record;
        put_header(record, 13, 1, body);
        expect_error("peer BGP ID/address truncated", record,
                     mrt_audit::Error::PeerAddressTruncated);
    }
    {
        // Keep the extra byte *inside* the record by inflating the length
        // field, so the peer parser (not the header loop) sees the tail.
        Bytes body;
        put_u32(body, 0x0A000001u);
        put_u16(body, 0);
        put_u32(body, 1u);
        put_u8(body, 0x00u);
        put_u32(body, 0x0A000002u);
        put_u32(body, 0xC0A80001u);
        put_u8(body, 0xEEu); // one trailing byte inside the record
        Bytes record;
        put_header(record, 13, 1, body);
        expect_error("peer table trailing bytes", record,
                     mrt_audit::Error::PeerTableTrailingBytes);
    }

    // --- Prefix validity ---------------------------------------------------
    {
        Bytes snap = make_peer_table(1);
        Bytes body;
        put_u32(body, 1u);
        put_u8(body, 33u); // invalid IPv4 prefix length
        put_bytes(body, 5);
        put_u16(body, 0u); // zero entries
        Bytes record;
        put_header(record, 13, 2, body);
        snap.insert(snap.end(), record.begin(), record.end());
        expect_error("ipv4 prefix too long", snap,
                     mrt_audit::Error::RibPrefixInvalid);
    }
    {
        Bytes snap = make_peer_table(1);
        Bytes body;
        put_u32(body, 1u);
        put_u8(body, 24u);
        put_bytes(body, 3);
        put_u16(body, 1u);
        put_u16(body, 0u);
        put_u32(body, 1u);
        put_u16(body, 1u); // attribute length 1 but no attribute bytes
        Bytes record;
        put_header(record, 13, 2, body);
        snap.insert(snap.end(), record.begin(), record.end());
        expect_error("rib record not closed / truncated attr", snap,
                     mrt_audit::Error::PathAttributeLengthOverflow);
    }

    // --- Deep attribute content rejection ----------------------------------
    {
        Bytes snap = make_peer_table(1);
        Bytes attr;
        put_u8(attr, 0x40u);
        put_u8(attr, 1u); // ORIGIN
        put_u8(attr, 1u);
        put_u8(attr, 9u); // illegal ORIGIN value
        Bytes rib = make_rib_v4(0, attr, 0);
        snap.insert(snap.end(), rib.begin(), rib.end());
        expect_error("malformed origin value", snap,
                     mrt_audit::Error::AttributeContentMalformed);
    }
    {
        // Deep checks can be disabled: same blob then validates closure only.
        Bytes snap = make_peer_table(1);
        Bytes attr;
        put_u8(attr, 0x40u);
        put_u8(attr, 1u);
        put_u8(attr, 1u);
        put_u8(attr, 9u);
        Bytes rib = make_rib_v4(0, attr, 0);
        snap.insert(snap.end(), rib.begin(), rib.end());
        mrt_audit::Options opts;
        opts.deep_attribute_checks = false;
        const auto r =
            mrt_audit::validate(snap.data(), snap.size(), opts);
        ++g_checks;
        if (!r.ok()) {
            ++g_failures;
            std::printf("FAIL deep-check opt-out still rejects\n");
        } else {
            std::printf("ok   deep-check opt-out accepts closed TLV\n");
        }
    }

    // --- Unknown subtype policy --------------------------------------------
    {
        Bytes body(8, 0);
        Bytes record;
        put_header(record, 13, 99, body);
        expect_ok("unknown subtype allowed by default", record);
        mrt_audit::Options strict;
        strict.allow_unknown_subtypes = false;
        const auto r =
            mrt_audit::validate(record.data(), record.size(), strict);
        ++g_checks;
        if (r.error != mrt_audit::Error::UnknownSubtypeDataPresent) {
            ++g_failures;
            std::printf("FAIL strict unknown subtype policy\n");
        } else {
            std::printf("ok   strict unknown subtype rejected\n");
        }
    }

    // --- RFC 8050 subtype matrix: every RIB variant parses cleanly --------
    {
        struct Case {
            std::uint16_t subtype;
            std::uint8_t family;
            bool add_path;
            bool et;
        };
        const Case cases[] = {
            {2, 0, false, false},   // RIB_IPV4_UNICAST
            {4, 1, false, false},   // RIB_IPV6_UNICAST
            {6, 2, false, false},   // RIB_GENERIC
            {8, 0, true, false},    // RIB_IPV4_UNICAST_ADDPATH
            {10, 1, true, false},   // RIB_IPV6_UNICAST_ADDPATH
            {9, 2, true, false},    // RIB_GENERIC_ADDPATH
            {11, 0, false, true},   // RIB_IPV4_UNICAST_ET
            {13, 1, false, true},   // RIB_IPV6_UNICAST_ET
            {12, 2, false, true},   // RIB_GENERIC_ET
            {14, 0, true, true},    // RIB_IPV4_UNICAST_ADDPATH_ET
            {16, 1, true, true},    // RIB_IPV6_UNICAST_ADDPATH_ET
            {17, 2, true, true},    // RIB_GENERIC_ADDPATH_ET
        };
        for (const Case& tc : cases) {
            Bytes snap = make_peer_table(1);
            Bytes body;
            put_u32(body, 1u); // sequence
            if (tc.et) {
                put_u32(body, 55u); // record-level microseconds
            }
            if (tc.family == 2) { // generic AFI/SAFI + NLRI
                put_u16(body, 1u);    // AFI IPv4
                put_u8(body, 1u);     // SAFI unicast
                put_u8(body, 4u);     // NLRI length: 1 len octet + 3 bytes
                put_u8(body, 24u);    // /24
                put_bytes(body, 3);   // prefix bytes
            } else if (tc.family == 1) { // IPv6 /64
                put_u8(body, 64u);
                put_bytes(body, 8);
            } else { // IPv4 /24
                put_u8(body, 24u);
                put_bytes(body, 3);
            }
            put_u16(body, 1u); // entry count
            put_u16(body, 0u); // peer index 0 (valid)
            put_u32(body, 7u); // originated seconds
            if (tc.add_path) {
                put_u32(body, 99u); // path identifier
            }
            if (tc.et) {
                put_u32(body, 88u); // originated microseconds
            }
            const Bytes attr = make_origin_attribute();
            put_u16(body, static_cast<std::uint16_t>(attr.size()));
            body.insert(body.end(), attr.begin(), attr.end());
            Bytes record;
            put_header(record, 13, tc.subtype, body);
            snap.insert(snap.end(), record.begin(), record.end());
            expect_ok("RFC8050 subtype matrix", snap);
        }
    }

    // --- IPv6 peer (Peer Type bit 0 set) + IPv6 RIB entry -----------------
    {
        Bytes pt_body;
        put_u32(pt_body, 0x20010DB8u); // collector BGP ID
        put_u16(pt_body, 0);
        put_u32(pt_body, 1u);          // one peer
        put_u8(pt_body, 0x01u);        // IPv6 peer, 16-bit AS field
        put_u32(pt_body, 0x0A000002u); // peer BGP ID
        put_bytes(pt_body, 16);        // 16-byte IPv6 address
        Bytes peer_table;
        put_header(peer_table, 13, 1, pt_body);

        Bytes body;
        put_u32(body, 1u);
        put_u8(body, 64u); // /64
        put_bytes(body, 8);
        put_u16(body, 1u);
        put_u16(body, 0u); // valid peer index
        put_u32(body, 7u);
        const Bytes attr = make_origin_attribute();
        put_u16(body, static_cast<std::uint16_t>(attr.size()));
        body.insert(body.end(), attr.begin(), attr.end());
        Bytes rib;
        put_header(rib, 13, 4, body); // RIB_IPV6_UNICAST

        Bytes snap;
        snap.insert(snap.end(), peer_table.begin(), peer_table.end());
        snap.insert(snap.end(), rib.begin(), rib.end());
        expect_ok("ipv6 peer + ipv6 rib entry", snap);

        // Corrupt the peer IP to be 4 bytes short: must be rejected.
        Bytes bad_pt = pt_body;
        bad_pt.resize(bad_pt.size() - 12); // drop 12 of the 16 IPv6 bytes
        Bytes bad_record;
        put_header(bad_record, 13, 1, bad_pt);
        expect_error("ipv6 peer address truncated", bad_record,
                     mrt_audit::Error::PeerAddressTruncated);
    }

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
