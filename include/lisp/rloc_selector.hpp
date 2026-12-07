// SPDX-License-Identifier: MIT
//
// RLOC selection for a LISP Map-Cache entry.
//
// Selection rules (see task specification, aligned with RFC 9300 RLOC
// priority/weight semantics):
//   * Priority 255 means "never select".
//   * The active primary set is the distinct smallest Priority value among
//     non-255 locators.
//   * Locators flagged Down by probe results are excluded.
//   * Within the surviving set, flows are spread by a deterministic flow hash
//     in proportion to Weight; if every Weight is zero the hash selects
//     uniformly.
//   * If the primary priority set has no Up locator, selection degrades to
//     the next-highest Priority set that still has an Up locator.
#pragma once

#include "ip_address.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace lisp {

constexpr uint8_t kPriorityNeverUse = 255;

struct Locator {
    IpAddress rloc;
    uint8_t priority = kPriorityNeverUse;
    uint8_t weight = 0;
    bool up = true;  // RLOC probe reachability state
    std::string label;

    bool operator==(const Locator& other) const noexcept {
        return rloc == other.rloc && priority == other.priority &&
               weight == other.weight && up == other.up && label == other.label;
    }
};

// Canonical flow identity.  The five-tuple fields are optional; `opaque` can
// carry any additional flow key material (e.g. inner header bytes).
struct Flow {
    IpAddress src{};
    IpAddress dst{};
    uint16_t src_port = 0;
    uint16_t dst_port = 0;
    uint8_t protocol = 0;
    std::vector<uint8_t> opaque;
};

// Deterministic, seed-independent 64-bit hash of arbitrary bytes
// (FNV-1a followed by the SplitMix64 avalanche mixer).
uint64_t hash_bytes(const uint8_t* data, size_t length) noexcept;
uint64_t hash_bytes(const std::vector<uint8_t>& data) noexcept;

// Stable canonical hash of a Flow (same Flow always yields same hash).
uint64_t hash_flow(const Flow& flow) noexcept;

// Builds the 32-bit LISP Locator-Status-Bits word: bit ordinal i (numbered
// from the least significant bit, RFC 9300) is set when locator[i] is Up.
uint32_t encode_locator_status_bits(const std::vector<Locator>& locators) noexcept;

class RlocSelector {
public:
    // Stateless selection over an explicit locator set using a caller-provided
    // flow hash.  Returns nullptr when no locator is selectable.
    static const Locator* select_by_hash(const std::vector<Locator>& locators,
                                         uint64_t flow_hash) noexcept;

    // Stateless selection that hashes the Flow itself.
    static const Locator* select_flow(const std::vector<Locator>& locators,
                                      const Flow& flow) noexcept {
        return select_by_hash(locators, hash_flow(flow));
    }

    // Registry-style API keyed by mapping key (typically the EID prefix text).
    void set_locators(const std::string& key, std::vector<Locator> locators);

    // Updates probe state of the RLOC matching `rloc`; returns false if absent.
    bool set_locator_up(const std::string& key, const IpAddress& rloc, bool up);

    const std::vector<Locator>* locators(const std::string& key) const;
    std::vector<Locator>* mutable_locators(const std::string& key);

    const Locator* select(const std::string& key, uint64_t flow_hash) const;
    const Locator* select_flow(const std::string& key, const Flow& flow) const;

    void erase(const std::string& key);
    void clear();
    size_t size() const noexcept { return sets_.size(); }

private:
    std::map<std::string, std::vector<Locator>> sets_;
};

}  // namespace lisp
