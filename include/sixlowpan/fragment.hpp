#ifndef SIXLOWPAN_FRAGMENT_HPP
#define SIXLOWPAN_FRAGMENT_HPP

#include "sixlowpan/clock.hpp"
#include "sixlowpan/types.hpp"

#include <functional>
#include <unordered_map>

namespace sixlowpan {

constexpr uint8_t kFrag1Dispatch = 0xC0;  // 11000xxx
constexpr uint8_t kFragnDispatch = 0xE0;  // 11100xxx
constexpr std::size_t kFragHeaderSize = 4;
constexpr uint64_t kReassemblyTimeoutMs = 60000;

struct FragmentConfig {
    std::size_t framePayloadSize = 96;  // 6LoWPAN frame payload budget
    uint16_t initialTag = 0;
};

// RFC 4944 FRAG1/FRAGN fragmenter. FRAG1 carries the first slice (which
// contains the IPHC header); subsequent slices use FRAGN.
class Fragmenter {
public:
    explicit Fragmenter(FragmentConfig config = {});

    // Splits a full 6LoWPAN payload (typically IPHC + NHC + transport data).
    // Each produced element is one frame payload including its FRAG header.
    Status fragment(const Bytes& datagram, std::vector<Bytes>& frames);

    uint16_t lastTag() const noexcept { return tag_; }

private:
    FragmentConfig config_;
    uint16_t tag_;
};

struct ReasmKey {
    LinkAddr linkSrc;
    LinkAddr linkDst;
    uint16_t datagramTag;
    uint16_t datagramSize;

    bool operator==(const ReasmKey& other) const noexcept {
        return linkSrc == other.linkSrc && linkDst == other.linkDst &&
               datagramTag == other.datagramTag &&
               datagramSize == other.datagramSize;
    }
};

struct ReasmKeyHash {
    std::size_t operator()(const ReasmKey& key) const noexcept {
        std::size_t value = std::hash<uint16_t>{}(key.datagramTag);
        value ^= std::hash<uint16_t>{}(key.datagramSize) + 0x9e3779b9 +
                 (value << 6) + (value >> 2);
        value ^= hashLink(key.linkSrc) + 0x9e3779b9 + (value << 6) + (value >> 2);
        value ^= hashLink(key.linkDst) + 0x9e3779b9 + (value << 6) + (value >> 2);
        return value;
    }

    static std::size_t hashLink(const LinkAddr& addr) noexcept {
        std::size_t value = std::hash<uint8_t>{}(addr.len);
        for (uint8_t i = 0; i < addr.len; ++i) {
            value ^= std::hash<uint8_t>{}(addr.mac[i]) + 0x9e3779b9 +
                     (value << 5) + (value >> 1);
        }
        return value;
    }
};

struct ReassemblySlot {
    uint16_t datagramSize = 0;
    uint64_t startedAtMs = 0;
    Bytes buffer;
    std::vector<bool> received;
    std::size_t grid = 0;  // FRAG1 payload length: grid spacing for FRAGN
    std::size_t filled = 0;
};

class Reassembler {
public:
    Reassembler();
    explicit Reassembler(std::shared_ptr<IClock> clock);

    // Feeds one frame payload. When the datagram is complete, output is
    // populated and Ok returned; Incomplete means more fragments are needed.
    // Overlapping fragments reject (and discard) the whole reassembly slot.
    Status process(const Bytes& frame, const LinkAddr& linkSrc,
                   const LinkAddr& linkDst, Bytes& output);

    void purgeExpired();
    std::size_t activeSlots() const { return slots_.size(); }
    void reset();

    // Test helpers.
    const ReassemblySlot* findSlot(const ReasmKey& key) const;

private:
    std::shared_ptr<IClock> clock_;
    std::unordered_map<ReasmKey, ReassemblySlot, ReasmKeyHash> slots_;

    Status handleFrag1(const uint8_t* data, std::size_t length,
                       const ReasmKey& key, uint64_t nowMs, Bytes& output);
    Status handleFragn(const uint8_t* data, std::size_t length,
                       const ReasmKey& key, uint64_t nowMs, Bytes& output);
    bool placeFragment(ReassemblySlot& slot, const uint8_t* payload,
                       std::size_t payloadLength, bool first,
                       std::size_t& offsetOut);
};

}  // namespace sixlowpan

#endif
