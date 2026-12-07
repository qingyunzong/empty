// SPDX-License-Identifier: MIT
//
// LISP Map-Versioning (RFC 6834 / RFC 9302) over the 12-bit Map-Version
// field carried in the data-plane header.
//
// Version number 0 is the special Null Map-Version: it means map-versioning
// is not enabled for the mapping and must not participate in ordering.  Valid
// versions are 1..4095; when a mapping update would wrap 4095 -> 0 the next
// usable value is 1 (the null value is skipped).
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace lisp {

constexpr uint16_t kMapVersionBits = 12;
constexpr uint16_t kMapVersionModulo = 1u << kMapVersionBits;  // 4096
constexpr uint16_t kMapVersionMax = kMapVersionModulo - 1;      // 4095
constexpr uint16_t kMapVersionMask12 = kMapVersionMax;           // 0x0FFF
constexpr uint16_t kMapVersionNull = 0;
constexpr uint16_t kMapVersionHalfCircle = 1u << (kMapVersionBits - 1);  // 2048

// True when `version` is a usable (non-null) Map-Version.
bool map_version_enabled(uint16_t version) noexcept;

// RFC 6834 circular-order test: returns true iff `candidate` is newer than
// `base`.  Both values MUST be non-null (1..4095); callers check
// map_version_enabled first.  The half-circle boundary at distance 2048 is
// considered "newer", exactly as the RFC step rule (<= 2**(N-1)).
bool map_version_is_newer(uint16_t candidate, uint16_t base) noexcept;

// RFC 6834 ordering of two versions.
// Returns -1 if `a` is older than `b`, 0 if equal, +1 if `a` is newer.
// Null operands are reported as equal (callers should treat them as disabled).
int map_version_compare(uint16_t a, uint16_t b) noexcept;

// Advances a mapping version by one change, wrapping modulo 4096 and skipping
// the reserved Null value 0 (4095 -> 1; 0 -> 1).
uint16_t next_map_version(uint16_t current) noexcept;

// ETR-side data-plane check: given the Dest Map-Version carried by a received
// encapsulated packet (the sender ITR's cached copy) and the local
// authoritative mapping version, returns true when the sender's cache is
// stale and an SMR / Map-Request refresh must be solicited.
bool sender_cache_is_stale(uint16_t header_version,
                           uint16_t authoritative_version) noexcept;

enum class VersionRelation {
    Disabled,        // one side is Null (versioning not enabled)
    Equal,           // same version
    ObservedNewer,   // advertised/observed version is ahead (refresh needed)
    ObservedOlder,   // advertised/observed version is behind (ignore)
};

VersionRelation evaluate_versions(uint16_t observed, uint16_t current) noexcept;

// A pending Solicit-Map-Request (SMR) refresh for one EID prefix.
struct SmrRequest {
    std::string prefix;
    uint16_t cached_version = kMapVersionNull;
    uint16_t observed_version = kMapVersionNull;
    std::string reason;
};

// Per-prefix tracker that compares peer-advertised versions against the
// cached mapping version and queues SMR requests when the peer is newer,
// including across the 4095 -> 1 wrap.
class MapVersionMonitor {
public:
    void set_cached_version(const std::string& prefix, uint16_t version);
    uint16_t cached_version(const std::string& prefix) const;
    bool has_prefix(const std::string& prefix) const;

    // Evaluates an observed (e.g. from a decoded LISP header or a Map-Reply)
    // peer version.  When it is newer than the cached version an SMR request
    // is queued and the relation is returned.
    VersionRelation observe(const std::string& prefix, uint16_t observed);

    // Removes and returns all queued SMR requests (the forwarding layer would
    // encode them as Map-Requests).
    std::vector<SmrRequest> take_pending_smr();
    size_t pending_count() const noexcept { return pending_.size(); }
    const std::vector<SmrRequest>& pending_smr() const noexcept { return pending_; }

    void clear();

private:
    std::map<std::string, uint16_t> cached_;
    std::vector<SmrRequest> pending_;
};

}  // namespace lisp
