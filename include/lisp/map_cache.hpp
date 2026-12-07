// SPDX-License-Identifier: MIT
//
// EID-to-RLOC Map-Cache built on two longest-prefix-match radix tries
// (one per address family).  It stores:
//   * positive mappings: prefix -> ordered RLOC set + Map-Version +
//     authoritative flag learned from Map-Replies;
//   * negative mappings: prefix -> NegativeAction (Natively-Forward /
//     Drop / Send-Map-Request) used to suppress unknown-prefix floods.
//
// More specific prefixes (positive or negative) always win LPM over coarser
// entries; in particular a more-specific positive mapping overrides a
// covering coarser negative cache for addresses inside the more-specific
// prefix while sibling ranges keep the negative action.
//
// TTL expiry is checked lazily on lookup (an expired deepest match falls
// back to the next valid covering prefix) and can be reclaimed eagerly with
// purge_expired().  Time is injected through lisp::Clock for deterministic
// tests and embeddings.
#pragma once

#include "radix_trie.hpp"
#include "rloc_selector.hpp"
#include "version.hpp"
#include "time.hpp"

#include <memory>
#include <string>
#include <vector>

namespace lisp {

// Negative Map-Reply action codes (LISP Map-Reply Action field, RFC 9301).
enum class NegativeAction : uint8_t {
    NoAction = 0,
    NativelyForward = 1,  // forward the packet outside the LISP overlay
    SendMapRequest = 2,   // re-query the mapping system
    Drop = 3,             // discard unknown-prefix traffic
};

const char* negative_action_name(NegativeAction action) noexcept;

// Maps the 2-bit wire Action code to the enum; unknown codes map to Drop
// (the safe negative-cache behavior).
NegativeAction negative_action_from_wire(uint8_t wire_code) noexcept;
uint8_t negative_action_to_wire(NegativeAction action) noexcept;

struct CacheEntry {
    IpPrefix prefix;

    // Negative-cache entries.
    bool negative = false;
    NegativeAction action = NegativeAction::NoAction;

    // Positive EID-to-RLOC mapping.  Locator order is the Map-Reply RLOC
    // record order, which also defines Locator-Status-Bit ordinals.
    std::vector<Locator> locators;

    // Map-Version of this mapping (0 = Null / versioning disabled).
    uint16_t map_version = 0;

    // Authoritative bit of the most recent Map-Reply that updated the entry.
    bool authoritative = false;

    Duration ttl{0};
    TimePoint created_at{};
    TimePoint expires_at{};

    bool is_expired(TimePoint now) const noexcept { return now >= expires_at; }

    bool has_usable_locator() const noexcept;
};

// Parsed/constructed Map-Reply payload accepted by apply_map_reply().
struct MapReplyUpdate {
    IpPrefix prefix;
    Duration ttl{std::chrono::minutes(1)};
    bool authoritative = true;
    uint16_t map_version = 0;

    // Positive reply.
    std::vector<Locator> locators;

    // Negative reply.
    bool negative = false;
    NegativeAction action = NegativeAction::Drop;
};

class MapCache {
public:
    MapCache();
    explicit MapCache(std::shared_ptr<Clock> clock);

    void set_clock(std::shared_ptr<Clock> clock);
    const std::shared_ptr<Clock>& clock() const noexcept { return clock_; }
    TimePoint now() const { return clock_->now(); }

    // Inserts/replaces a positive EID-to-RLOC mapping at `prefix`.
    void insert_mapping(const IpPrefix& prefix, std::vector<Locator> locators,
                         Duration ttl, uint16_t map_version = 0,
                         bool authoritative = true);

    // Inserts/replaces a negative cache entry with an action code.
    void insert_negative(const IpPrefix& prefix, NegativeAction action,
                        Duration ttl, bool authoritative = true,
                        uint16_t map_version = 0);

    // Applies a Map-Reply (positive or negative), refreshing TTL and the
    // authoritative flag.
    void apply_map_reply(const MapReplyUpdate& reply);

    // Longest-prefix match of the best non-expired entry covering `address`.
    // Returns nullptr on cache miss.  Expired deeper entries are skipped and
    // do not shadow shorter valid prefixes.
    const CacheEntry* lookup(const IpAddress& address) const;
    const CacheEntry* lookup(const IpAddress& address, TimePoint now) const;

    // Exact-prefix lookup (does not apply expiry filtering).
    const CacheEntry* find_exact(const IpPrefix& prefix) const;

    // Updates probe reachability of one RLOC inside an exact positive entry.
    bool set_locator_up(const IpPrefix& prefix, const IpAddress& rloc, bool up);

    // Removes an exact prefix entry (and prunes empty trie nodes).
    bool erase(const IpPrefix& prefix);

    // Reclaims all expired entries; returns the number removed.
    size_t purge_expired();
    size_t purge_expired(TimePoint now);

    size_t size() const noexcept;
    bool empty() const noexcept;
    void clear();

    // All stored entries (used by diagnostics/tests).  Pointers are valid
    // until the next mutation of the cache.
    std::vector<const CacheEntry*> snapshot() const;

private:
    using TrieV4 = RadixTrie<32, CacheEntry>;
    using TrieV6 = RadixTrie<128, CacheEntry>;

    TrieV4& trie_v4() noexcept { return trie_v4_; }
    TrieV6& trie_v6() noexcept { return trie_v6_; }
    const TrieV4& trie_v4() const noexcept { return trie_v4_; }
    const TrieV6& trie_v6() const noexcept { return trie_v6_; }

    std::shared_ptr<Clock> clock_;
    TrieV4 trie_v4_;
    TrieV6 trie_v6_;
};

// Convenience: select an RLOC from a cache entry using a flow hash.
const Locator* select_from_entry(const CacheEntry& entry, uint64_t flow_hash) noexcept;
const Locator* select_flow_from_entry(const CacheEntry& entry, const Flow& flow) noexcept;

}  // namespace lisp
