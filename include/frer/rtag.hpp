#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace frer {

/// IEEE 802.1CB-2017 R-TAG EtherType (clause 7.3).
constexpr uint16_t kRtagEtherType = 0xF1C1U;

/// R-TAG is exactly 6 octets on the wire: EtherType(2) + Reserved(2) +
/// SequenceNumber(2), all multi-byte fields big-endian (network order).
constexpr std::size_t kRtagHeaderSize = 6U;

/// Sequence number space of the 16-bit R-TAG field.
constexpr uint32_t kSequenceSpace = 65536U;
constexpr uint16_t kSequenceMask = 0xFFFFU;

/// The Redundancy Tag (R-TAG) header.
///
/// Wire layout (IEEE 802.1CB-2017 Figure 7-2 / clause 7.3):
/// @code
///   octet 0..1 : R-TAG EtherType = 0xF1C1
///   octet 2..3 : Reserved, transmitted as 0x0000
///   octet 4..5 : Sequence number (uint16, wraps modulo 2^16)
/// @endcode
struct RTag {
    uint16_t etherType = kRtagEtherType;
    uint16_t reserved = 0;
    uint16_t sequence = 0;

    /// Build a canonical R-TAG carrying the given sequence number.
    static RTag make(uint16_t sequenceNumber, uint16_t reservedField = 0);

    /// True when the EtherType field identifies an R-TAG.
    bool isValid() const;

    /// True when the reserved field follows the standard (all zero).
    bool isCanonical() const;

    /// Encode the 6-byte tag in big-endian order.
    std::vector<uint8_t> encode() const;

    /// Encode into a caller buffer. Returns kRtagHeaderSize on success and
    /// 0 when @p capacity is too small.
    std::size_t encodeInto(uint8_t* buffer, std::size_t capacity) const;

    /// Decode a 6-byte tag. Only the EtherType is validated; the reserved
    /// field is preserved in @p out so strict callers can inspect it.
    static bool decode(const uint8_t* data, std::size_t length, RTag& out);
    static bool decode(const std::vector<uint8_t>& bytes, RTag& out);
};

/// Signed modulo-2^16 sequence difference.
///
/// Implements the exact expression used by the IEEE 802.1CB recovery
/// pseudocode (7.4.3.4):
/// @code
///   delta = (sequence_number - RecovSeqNum) & (RecovSeqSpace - 1);
///   if (delta & (RecovSeqSpace / 2)) delta -= RecovSeqSpace;
/// @endcode
/// The result lies in [-32768, 32767]; positive means the received
/// sequence is ahead of @p from, negative means it is behind.
int signedSequenceDelta(uint16_t from, uint16_t to);

/// 16-bit monotonic sequence generator for the FRER Sequence Generation
/// function (IEEE 802.1CB-2017 clause 7.4.1).
///
/// The counter advances modulo 2^16, so 0xFFFF is followed by 0x0000.
/// One generator instance serves one sequence space of a compound stream;
/// every replica of the same original frame is tagged with the same value
/// returned by a single @ref nextSequence call.
class SequenceGenerator {
public:
    explicit SequenceGenerator(uint16_t initial = 0);

    /// Issue the next sequence number and advance the counter.
    uint16_t nextSequence();

    /// Last issued sequence number (before any call the initial value is
    /// returned).
    uint16_t current() const;

    /// Re-anchor the counter (e.g. after a SequenceGeneration reset).
    void reset(uint16_t initial = 0);

    /// Total number of values issued since construction/reset.
    uint64_t issuedCount() const;

private:
    uint16_t current_;
    uint64_t issued_ = 0;
};

/// One egress copy (replica) of an original frame.
///
/// FRER replication sends identical frames over multiple member paths with
/// the *same* R-TAG sequence number; @p pathId is forwarding-plane
/// metadata identifying the disjoint member path. The R-TAG wire header
/// itself contains no path identifier (stream identification maps frames
/// to the compound stream at the recovery point).
struct Replica {
    uint16_t sequence = 0;
    uint32_t pathId = 0;
    std::vector<uint8_t> rtag;  ///< Encoded 6-byte R-TAG.
};

/// Sender-side FRER helper: allocates one sequence per original frame and
/// produces one identically-sequenced R-TAG replica per configured path.
class FrerTransmitter {
public:
    explicit FrerTransmitter(uint16_t initialSequence = 0);

    SequenceGenerator& generator();
    const SequenceGenerator& generator() const;

    /// Allocate the sequence number for a new original frame.
    uint16_t allocateSequence();

    /// Build the canonical R-TAG for a sequence number.
    RTag buildTag(uint16_t sequence) const;

    /// Fan out one replica per explicit path id. Every returned replica
    /// carries the same sequence number.
    std::vector<Replica> fanOut(const std::vector<uint32_t>& pathIds);

    /// Fan out @p pathCount replicas with path ids 0..pathCount-1.
    std::vector<Replica> fanOut(uint32_t pathCount);

private:
    SequenceGenerator generator_;
};

/// Parse an R-TAG placed immediately after the 12-byte Ethernet MAC header
/// (DA+SA), i.e. at byte offset 12, in the standard "tag like a VLAN tag"
/// position. Returns false when the EtherType at that offset is not
/// 0xF1C1 or the buffer is shorter than the tag.
bool parseRTagFromEthernet(const uint8_t* frame, std::size_t frameLength,
                           RTag& out);
bool parseRTagFromEthernet(const std::vector<uint8_t>& frame, RTag& out);

/// Insert a 6-byte R-TAG at offset 12 (right after DA+SA) of an Ethernet
/// frame. The original EtherType and payload follow the inserted tag, so
/// the returned frame is @p frameLength + 6 bytes long.
std::vector<uint8_t> insertRTagAfterMacs(const uint8_t* frame,
                                         std::size_t frameLength,
                                         const RTag& tag);
std::vector<uint8_t> insertRTagAfterMacs(const std::vector<uint8_t>& frame,
                                         const RTag& tag);

} // namespace frer
