// SPDX-License-Identifier: MIT
//
// mrt_audit.hpp - embeddable, allocation-free, read-only MRT route snapshot
// validator (RFC 6396 MRT common header / TABLE_DUMP_V2, RFC 8050 extended
// timestamps and ADD-PATH).
//
// The library is a single C++20 header with no heap allocation, no exceptions
// on the validation path and no global mutable state. All parsing goes through
// strictly bounded byte cursors, so every read is provably inside the supplied
// buffer: there is no unchecked pointer arithmetic and no type punning, hence
// no undefined behaviour even on deliberately malformed input. validate() is
// reentrant and safe to invoke concurrently on distinct (or identical,
// read-only) buffers.
#ifndef MRT_AUDIT_MRT_AUDIT_HPP
#define MRT_AUDIT_MRT_AUDIT_HPP

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mrt_audit {

// Exact failure modes; each value maps to one boundary or binding rule.
enum class Error : std::uint8_t {
    None = 0,
    CommonHeaderTruncated,       // fewer than 12 bytes remain for a header
    RecordLengthOutOfBounds,     // length field runs past the stream tail
    ExtendedTimestampMissing,    // RFC 8050 ET subtype without its 4-byte field
    PeerTableTruncated,          // collector/view/count/peer header incomplete
    PeerTableTrailingBytes,      // peer entries do not exactly close the record
    PeerTypeReservedBits,        // Peer Type byte carries an undefined bit
    PeerAddressTruncated,        // peer BGP ID / IP address bytes missing
    RibPrefixTruncated,          // prefix length or prefix bytes overrun record
    RibPrefixInvalid,            // prefix bit length exceeds address family
    RibEntryTruncated,           // entry count or an entry header is incomplete
    RibRecordNotClosed,          // bytes remain after the last RIB entry
    PeerIndexOutOfBounds,        // RIB entry references an undefined peer
    PathAttributeLengthOverflow, // attribute blob overruns the MRT record tail
    PathAttributeTruncated,      // one attribute TLV header/value is incomplete
    AttributeContentMalformed,   // nested attribute structure is inconsistent
    UnknownSubtypeDataPresent,   // unrecognised subtype rejected by policy
};

struct Options {
    // When true, records of an unrecognised TABLE_DUMP_V2 subtype are counted
    // and skipped. Their common-header boundaries are still fully enforced.
    bool allow_unknown_subtypes = true;
    // When true, well-known path attributes get nested structural checks
    // (AS_PATH segments, MP_REACH/MP_UNREACH, communities, ...) on top of TLV
    // closure.
    bool deep_attribute_checks = true;
};

struct Stats {
    std::uint64_t records = 0;
    std::uint64_t table_dump_v2_records = 0;
    std::uint64_t peer_index_tables = 0;
    std::uint64_t rib_entries = 0;
    std::uint64_t path_attributes = 0;
    std::uint64_t extended_timestamp_records = 0;
    std::uint64_t unknown_subtype_records = 0;
    std::uint64_t bytes_scanned = 0; // always equals the input size
};

struct Result {
    Error error = Error::None;
    std::size_t offset = 0;         // byte offset of the offending record/field
    std::uint64_t record_index = 0; // zero-based index of the failing record
    Stats stats{};

    [[nodiscard]] bool ok() const noexcept { return error == Error::None; }
    explicit operator bool() const noexcept { return ok(); }
};

namespace detail {

// Strictly bounded byte window. Every accessor fails once the cursor would
// leave [base, base + size); the parser aborts at once, so no read can escape
// the caller-provided buffer.
class Cursor {
public:
    Cursor() noexcept : base_(nullptr), end_(nullptr), pos_(nullptr) {}
    Cursor(const std::uint8_t* p, std::size_t n) noexcept
        : base_(p), end_(p + n), pos_(p) {}

    [[nodiscard]] const std::uint8_t* ptr() const noexcept { return pos_; }
    [[nodiscard]] std::size_t remaining() const noexcept {
        return static_cast<std::size_t>(end_ - pos_);
    }
    [[nodiscard]] std::size_t consumed() const noexcept {
        return static_cast<std::size_t>(pos_ - base_);
    }
    [[nodiscard]] bool empty() const noexcept { return pos_ == end_; }

    [[nodiscard]] bool skip(std::size_t n) noexcept {
        if (n > remaining()) [[unlikely]] {
            return false;
        }
        pos_ += n;
        return true;
    }

    [[nodiscard]] bool read_u8(std::uint8_t& v) noexcept {
        if (remaining() < 1) [[unlikely]] {
            return false;
        }
        v = *pos_;
        ++pos_;
        return true;
    }

    [[nodiscard]] bool read_u16(std::uint16_t& v) noexcept {
        if (remaining() < 2) [[unlikely]] {
            return false;
        }
        v = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(pos_[0]) << 8) |
            static_cast<std::uint16_t>(pos_[1]));
        pos_ += 2;
        return true;
    }

    [[nodiscard]] bool read_u32(std::uint32_t& v) noexcept {
        if (remaining() < 4) [[unlikely]] {
            return false;
        }
        v = (static_cast<std::uint32_t>(pos_[0]) << 24) |
            (static_cast<std::uint32_t>(pos_[1]) << 16) |
            (static_cast<std::uint32_t>(pos_[2]) << 8) |
            static_cast<std::uint32_t>(pos_[3]);
        pos_ += 4;
        return true;
    }

    // Open an independent sub-window of exactly n bytes and advance past it.
    // The smaller boundary is what keeps attribute/RIB parsing inside the
    // enclosing MRT record.
    [[nodiscard]] bool sub_cursor(std::size_t n, Cursor& out) noexcept {
        if (n > remaining()) [[unlikely]] {
            return false;
        }
        out = Cursor(pos_, n);
        pos_ += n;
        return true;
    }

private:
    const std::uint8_t* base_;
    const std::uint8_t* end_;
    const std::uint8_t* pos_;
};

// RFC 4271 / RFC 4760 / RFC 8092 nested content checks; all linear walks over
// an already bounded value window.
inline bool validate_nlri_blob(Cursor c) noexcept {
    while (!c.empty()) {
        std::uint8_t prefix_bits;
        if (!c.read_u8(prefix_bits)) {
            return false;
        }
        const std::size_t prefix_bytes =
            (static_cast<std::size_t>(prefix_bits) + 7u) / 8u;
        if (!c.skip(prefix_bytes)) {
            return false;
        }
    }
    return true;
}

// TABLE_DUMP_V2 always carries 4-byte AS numbers in AS_PATH/AS4_PATH.
inline bool validate_as_path_like(Cursor c) noexcept {
    while (!c.empty()) {
        std::uint8_t segment_type;
        std::uint8_t segment_count;
        if (!c.read_u8(segment_type) || !c.read_u8(segment_count)) {
            return false;
        }
        if (segment_type != 1 && segment_type != 2) { // AS_SET / AS_SEQUENCE
            return false;
        }
        if (!c.skip(static_cast<std::size_t>(segment_count) * 4u)) {
            return false;
        }
    }
    return true;
}

// Validate the interior of one known attribute TLV by type. Unknown types are
// accepted: their TLV closure is already guaranteed by the caller.
inline bool validate_attribute_content(std::uint8_t type,
                                       const std::uint8_t* value,
                                       std::size_t length) noexcept {
    Cursor c(value, length);
    switch (type) {
    case 1: // ORIGIN: one octet, values 0..2
        if (length != 1) {
            return false;
        }
        return value[0] <= 2;
    case 2:  // AS_PATH (4-byte ASNs in TABLE_DUMP_V2)
    case 17: // AS4_PATH
        return validate_as_path_like(std::move(c));
    case 3: // NEXT_HOP: IPv4
        return length == 4;
    case 4: // MULTI_EXIT_DISC
    case 5: // LOCAL_PREF
    case 9: // ORIGINATOR_ID
        return length == 4;
    case 6: // ATOMIC_AGGREGATE
        return length == 0;
    case 7:  // AGGREGATOR (4-byte ASN form): ASN + BGP ID
    case 18: // AS4_AGGREGATOR
        return length == 8;
    case 8:  // COMMUNITIES (RFC 1997): 4-byte values
    case 10: // CLUSTER_LIST: 4-byte cluster IDs
        return length % 4u == 0;
    case 14: { // MP_REACH_NLRI (RFC 4760)
        std::uint16_t afi;
        std::uint8_t safi;
        std::uint8_t nh_length;
        if (!c.read_u16(afi) || !c.read_u8(safi) ||
            !c.read_u8(nh_length) || !c.skip(nh_length) || !c.skip(1)) {
            return false;
        }
        return validate_nlri_blob(
            Cursor(value + c.consumed(), length - c.consumed()));
    }
    case 15: { // MP_UNREACH_NLRI (RFC 4760)
        std::uint16_t afi;
        std::uint8_t safi;
        if (!c.read_u16(afi) || !c.read_u8(safi)) {
            return false;
        }
        return validate_nlri_blob(
            Cursor(value + c.consumed(), length - c.consumed()));
    }
    case 16: // EXTENDED_COMMUNITIES (RFC 4360): 8-byte values
        return length % 8u == 0;
    case 32: // LARGE_COMMUNITY (RFC 8092): 12-byte values
        return length % 12u == 0;
    default:
        return true; // unknown but length-bounded attribute is acceptable
    }
}

// Walk the complete path attribute block of one RIB entry. The block is handed
// over as an independent cursor whose end is the MRT record boundary, so a
// malicious attribute length can never scan beyond the record tail.
inline Error validate_path_attributes(Cursor block, bool deep,
                                      std::uint64_t& counted) noexcept {
    while (!block.empty()) {
        std::uint8_t flags;
        std::uint8_t type;
        if (!block.read_u8(flags) || !block.read_u8(type)) {
            return Error::PathAttributeTruncated;
        }
        std::size_t attr_len;
        if ((flags & 0x10u) != 0) { // Extended-length bit
            std::uint16_t wide;
            if (!block.read_u16(wide)) {
                return Error::PathAttributeTruncated;
            }
            attr_len = wide;
        } else {
            std::uint8_t narrow;
            if (!block.read_u8(narrow)) {
                return Error::PathAttributeTruncated;
            }
            attr_len = narrow;
        }
        if (attr_len > block.remaining()) {
            // The precise overflow class the audit must catch.
            return Error::PathAttributeLengthOverflow;
        }
        const std::uint8_t* value = block.ptr();
        if (deep && !validate_attribute_content(type, value, attr_len)) {
            return Error::AttributeContentMalformed;
        }
        if (!block.skip(attr_len)) {
            return Error::PathAttributeTruncated;
        }
        ++counted;
    }
    return Error::None;
}

// TABLE_DUMP_V2 subtype classification (RFC 6396 + RFC 8050).
// family: 0 = IPv4 unicast, 1 = IPv6 unicast, 2 = generic (AFI/SAFI prefixes).
struct RibSubtypeInfo {
    bool valid;
    bool is_peer_table;
    bool add_path;
    bool extended_timestamp;
    std::uint8_t family;
};

inline RibSubtypeInfo classify_tdv2_subtype(std::uint16_t s) noexcept {
    switch (s) {
    case 1:
        return {true, true, false, false, 0};
    case 2:
        return {true, false, false, false, 0};
    case 3:
        return {true, false, false, false, 2};
    case 4:
        return {true, false, false, false, 1};
    case 6:
        return {true, false, false, false, 2};
    case 8:
        return {true, false, true, false, 0};
    case 9:
        return {true, false, true, false, 2};
    case 10:
        return {true, false, true, false, 1};
    case 11:
        return {true, false, false, true, 0};
    case 12:
        return {true, false, false, true, 2};
    case 13:
        return {true, false, false, true, 1};
    case 14:
        return {true, false, true, true, 0};
    case 15:
        return {true, false, true, true, 2};
    case 16:
        return {true, false, true, true, 1};
    case 17:
        return {true, false, true, true, 2};
    default:
        return {false, false, false, false, 0};
    }
}

// RFC 8050 extended-timestamp BGP4MP subtype range (BGP4MP_ET_*).
inline bool is_bgp4mp_et_subtype(std::uint16_t s) noexcept {
    return s >= 10 && s <= 13;
}

// Parse one PEER_INDEX_TABLE inside an already bounded record window.
inline Error parse_peer_index_table(Cursor rec,
                                    std::uint32_t& peer_count) noexcept {
    if (!rec.skip(4)) { // Collector BGP Identifier
        return Error::PeerTableTruncated;
    }
    std::uint16_t view_name_len;
    if (!rec.read_u16(view_name_len) || !rec.skip(view_name_len)) {
        return Error::PeerTableTruncated;
    }
    if (!rec.read_u32(peer_count)) {
        return Error::PeerTableTruncated;
    }
    for (std::uint32_t i = 0; i < peer_count; ++i) {
        std::uint8_t peer_type;
        if (!rec.read_u8(peer_type)) {
            return Error::PeerTableTruncated;
        }
        // RFC 6396 section 4.3.1: bit 0 selects the IP family (0=IPv4,
        // 1=IPv6), bit 1 selects AS number size (0=16-bit, 1=32-bit); all
        // other bits are reserved and must be zero.
        if ((peer_type & 0xFCu) != 0) {
            return Error::PeerTypeReservedBits;
        }
        if (!rec.skip(4)) { // Peer BGP Identifier
            return Error::PeerAddressTruncated;
        }
        const std::size_t ip_bytes = (peer_type & 0x01u) != 0 ? 16u : 4u;
        if (!rec.skip(ip_bytes)) { // Peer IP Address
            return Error::PeerAddressTruncated;
        }
    }
    // The peer block must close exactly at the MRT record tail.
    if (!rec.empty()) {
        return Error::PeerTableTrailingBytes;
    }
    return Error::None;
}

// Skip one NLRI prefix. IPv4/IPv6 prefixes carry a single bit-length octet;
// generic RIB prefixes carry AFI(2) + SAFI(1) + NLRI length(1) first.
inline Error skip_rib_prefix(Cursor& rec, std::uint8_t family,
                             std::uint8_t& prefix_bits_out) noexcept {
    std::uint8_t max_bits;
    if (family == 2) { // RIB_GENERIC: AFI, SAFI, then one-byte NLRI length
        std::uint16_t afi;
        std::uint8_t safi;
        std::uint8_t nlri_len;
        if (!rec.read_u16(afi) || !rec.read_u8(safi) ||
            !rec.read_u8(nlri_len)) {
            return Error::RibPrefixTruncated;
        }
        Cursor nlri;
        if (!rec.sub_cursor(nlri_len, nlri)) {
            return Error::RibPrefixTruncated;
        }
        max_bits = (afi == 2u) ? 32u : 128u;
        // The bounded NLRI blob holds one prefix: a bit-length octet followed
        // by the rounded-up prefix bytes (RFC 6396 section 4.3.4).
        std::uint8_t prefix_bits = 0;
        if (!nlri.empty()) {
            if (!nlri.read_u8(prefix_bits) || prefix_bits > max_bits) {
                return prefix_bits > max_bits ? Error::RibPrefixInvalid
                                              : Error::RibPrefixTruncated;
            }
            const std::size_t prefix_bytes =
                (static_cast<std::size_t>(prefix_bits) + 7u) / 8u;
            if (!nlri.skip(prefix_bytes) || !nlri.empty()) {
                return Error::RibRecordNotClosed;
            }
        }
        prefix_bits_out = prefix_bits;
        return Error::None;
    }
    if (family == 1) { // IPv6 unicast
        max_bits = 128u;
    } else { // IPv4 unicast
        max_bits = 32u;
    }
    std::uint8_t prefix_bits;
    if (!rec.read_u8(prefix_bits)) {
        return Error::RibPrefixTruncated;
    }
    if (prefix_bits > max_bits) {
        return Error::RibPrefixInvalid;
    }
    prefix_bits_out = prefix_bits;
    const std::size_t prefix_bytes =
        (static_cast<std::size_t>(prefix_bits) + 7u) / 8u;
    if (!rec.skip(prefix_bytes)) {
        return Error::RibPrefixTruncated;
    }
    return Error::None;
}

// Parse one RIB record (all RFC 6396 / RFC 8050 RIB subtypes) inside a bounded
// record window. The record-level ET microsecond field, if present, has already
// been consumed by the caller.
inline Error parse_rib_record(Cursor rec, std::uint8_t family, bool add_path,
                              bool entry_et, std::uint32_t peer_count,
                              const Options& opts, Stats& stats) noexcept {
    std::uint32_t sequence_number;
    if (!rec.read_u32(sequence_number)) {
        return Error::RibEntryTruncated;
    }
    std::uint8_t prefix_bits = 0;
    Error prefix_error = skip_rib_prefix(rec, family, prefix_bits);
    if (prefix_error != Error::None) {
        return prefix_error;
    }
    std::uint16_t entry_count;
    if (!rec.read_u16(entry_count)) {
        return Error::RibEntryTruncated;
    }
    for (std::uint16_t i = 0; i < entry_count; ++i) {
        std::uint16_t peer_index;
        if (!rec.read_u16(peer_index)) {
            return Error::RibEntryTruncated;
        }
        // Peer index binding: every reference must name a declared peer.
        if (peer_index >= peer_count) {
            return Error::PeerIndexOutOfBounds;
        }
        if (!rec.skip(4)) { // Originated Timestamp (seconds)
            return Error::RibEntryTruncated;
        }
        if (add_path && !rec.skip(4)) { // Path Identifier
            return Error::RibEntryTruncated;
        }
        if (entry_et && !rec.skip(4)) { // Originated Timestamp (microseconds)
            return Error::RibEntryTruncated;
        }
        std::uint16_t attr_length;
        if (!rec.read_u16(attr_length)) {
            return Error::RibEntryTruncated;
        }
        Cursor attr_block;
        if (!rec.sub_cursor(attr_length, attr_block)) {
            // Attribute blob overruns the enclosing MRT record.
            return Error::PathAttributeLengthOverflow;
        }
        Error attr_error = validate_path_attributes(
            attr_block, opts.deep_attribute_checks, stats.path_attributes);
        if (attr_error != Error::None) {
            return attr_error;
        }
        ++stats.rib_entries;
    }
    if (!rec.empty()) {
        return Error::RibRecordNotClosed;
    }
    return Error::None;
}

// Stream-wide validation state; a fresh instance per validate() call keeps the
// routine reentrant and free of any shared mutable state.
struct EngineState {
    std::uint32_t peer_count = 0;
};

inline Result validate_impl(const std::uint8_t* data, std::size_t size,
                            const Options& opts) noexcept {
    Result result;
    EngineState state;
    Cursor stream(data, size);
    std::uint64_t record_index = 0;

    while (!stream.empty()) {
        const std::size_t record_offset = stream.consumed();
        std::uint32_t timestamp;
        std::uint16_t mrt_type;
        std::uint16_t mrt_subtype;
        std::uint32_t record_length;
        if (!stream.read_u32(timestamp) || !stream.read_u16(mrt_type) ||
            !stream.read_u16(mrt_subtype) || !stream.read_u32(record_length)) {
            result.error = Error::CommonHeaderTruncated;
            result.offset = record_offset;
            result.record_index = record_index;
            result.stats.bytes_scanned = size;
            return result;
        }
        Cursor record;
        if (!stream.sub_cursor(record_length, record)) {
            result.error = Error::RecordLengthOutOfBounds;
            result.offset = record_offset;
            result.record_index = record_index;
            result.stats.bytes_scanned = size;
            return result;
        }
        ++result.stats.records;

        if (mrt_type == 13) { // TABLE_DUMP_V2
            ++result.stats.table_dump_v2_records;
            RibSubtypeInfo info = classify_tdv2_subtype(mrt_subtype);
            if (!info.valid) {
                ++result.stats.unknown_subtype_records;
                if (!opts.allow_unknown_subtypes) {
                    result.error = Error::UnknownSubtypeDataPresent;
                    result.offset = record_offset;
                    result.record_index = record_index;
                    result.stats.bytes_scanned = size;
                    return result;
                }
            } else if (info.is_peer_table) {
                std::uint32_t declared_peers = 0;
                Error peer_error =
                    parse_peer_index_table(record, declared_peers);
                if (peer_error != Error::None) {
                    result.error = peer_error;
                    result.offset = record_offset;
                    result.record_index = record_index;
                    result.stats.bytes_scanned = size;
                    return result;
                }
                state.peer_count = declared_peers;
                ++result.stats.peer_index_tables;
            } else {
                // RFC 8050 record-level extended timestamp: a four-byte
                // microsecond field immediately follows the common header.
                if (info.extended_timestamp) {
                    if (record.remaining() < 4) {
                        result.error = Error::ExtendedTimestampMissing;
                        result.offset = record_offset;
                        result.record_index = record_index;
                        result.stats.bytes_scanned = size;
                        return result;
                    }
                    static_cast<void>(record.skip(4));
                    ++result.stats.extended_timestamp_records;
                }
                Error rib_error = parse_rib_record(
                    record, info.family, info.add_path,
                    info.extended_timestamp, state.peer_count, opts,
                    result.stats);
                if (rib_error != Error::None) {
                    result.error = rib_error;
                    result.offset = record_offset;
                    result.record_index = record_index;
                    result.stats.bytes_scanned = size;
                    return result;
                }
            }
        } else if (mrt_type == 16 || mrt_type == 17) { // BGP4MP
            if (is_bgp4mp_et_subtype(mrt_subtype)) {
                if (record.remaining() < 4) {
                    result.error = Error::ExtendedTimestampMissing;
                    result.offset = record_offset;
                    result.record_index = record_index;
                    result.stats.bytes_scanned = size;
                    return result;
                }
                static_cast<void>(record.skip(4));
                ++result.stats.extended_timestamp_records;
            }
            // BGP4MP payloads are not route-snapshot RIBs; the record boundary
            // is already enforced by the common-header loop.
        }
        // Every other MRT type is safely skipped: the 12-byte header length is
        // the sole trusted delimiter and has already been bounded.
        ++record_index;
    }

    result.stats.bytes_scanned = size;
    return result;
}

} // namespace detail

// Validate a contiguous MRT byte buffer. Never throws, never allocates and
// never reads outside [data, data + size). Safe for concurrent invocation.
inline Result validate(const std::uint8_t* data, std::size_t size,
                       const Options& options = Options{}) noexcept {
    if (data == nullptr && size != 0) {
        Result result;
        result.error = Error::CommonHeaderTruncated;
        result.stats.bytes_scanned = 0;
        return result;
    }
    if (size == 0) {
        return Result{};
    }
    return detail::validate_impl(data, size, options);
}

inline Result validate(std::string_view buffer,
                       const Options& options = Options{}) noexcept {
    return validate(reinterpret_cast<const std::uint8_t*>(buffer.data()),
                    buffer.size(), options);
}

// Human-readable name for an error code (useful for CLI/log output).
inline std::string_view error_name(Error error) noexcept {
    switch (error) {
    case Error::None:
        return "None";
    case Error::CommonHeaderTruncated:
        return "CommonHeaderTruncated";
    case Error::RecordLengthOutOfBounds:
        return "RecordLengthOutOfBounds";
    case Error::ExtendedTimestampMissing:
        return "ExtendedTimestampMissing";
    case Error::PeerTableTruncated:
        return "PeerTableTruncated";
    case Error::PeerTableTrailingBytes:
        return "PeerTableTrailingBytes";
    case Error::PeerTypeReservedBits:
        return "PeerTypeReservedBits";
    case Error::PeerAddressTruncated:
        return "PeerAddressTruncated";
    case Error::RibPrefixTruncated:
        return "RibPrefixTruncated";
    case Error::RibPrefixInvalid:
        return "RibPrefixInvalid";
    case Error::RibEntryTruncated:
        return "RibEntryTruncated";
    case Error::RibRecordNotClosed:
        return "RibRecordNotClosed";
    case Error::PeerIndexOutOfBounds:
        return "PeerIndexOutOfBounds";
    case Error::PathAttributeLengthOverflow:
        return "PathAttributeLengthOverflow";
    case Error::PathAttributeTruncated:
        return "PathAttributeTruncated";
    case Error::AttributeContentMalformed:
        return "AttributeContentMalformed";
    case Error::UnknownSubtypeDataPresent:
        return "UnknownSubtypeDataPresent";
    }
    return "Unknown";
}

} // namespace mrt_audit

#endif // MRT_AUDIT_MRT_AUDIT_HPP
