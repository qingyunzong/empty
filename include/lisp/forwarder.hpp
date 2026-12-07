// SPDX-License-Identifier: MIT
//
// Thin embeddable facade that wires the Map-Cache, RLOC selector,
// Map-Version monitor and 8-byte header codec into one ITR-style forwarding
// decision point.  A router embedding this library typically calls route()
// per inner packet, then encode()s the returned LISP header and hands the
// selected RLOC to its underlay send path; pending SMR requests are drained
// and turned into Map-Requests.
#pragma once

#include "lisp_header.hpp"
#include "map_cache.hpp"
#include "version.hpp"

#include <optional>

namespace lisp {

enum class RouteKind {
    Miss,              // no covering cache entry -> trigger Map-Request
    Negative,          // negative cache hit: apply the negative action
    Forward,           // positive mapping with a selected Up RLOC
    NoUsableRloc,     // positive entry exists but every RLOC is Down/255
};

struct RouteDecision {
    RouteKind kind = RouteKind::Miss;
    IpAddress destination;
    uint64_t flow_hash = 0;

    // Borrowed pointers into the Map-Cache; valid until the cache is mutated.
    const CacheEntry* entry = nullptr;
    const Locator* locator = nullptr;

    NegativeAction negative_action = NegativeAction::NoAction;
    std::string prefix_text;

    bool should_forward() const noexcept { return kind == RouteKind::Forward; }
    bool should_drop() const noexcept {
        return kind == RouteKind::Negative &&
               negative_action == NegativeAction::Drop;
    }
    bool should_natively_forward() const noexcept {
        return kind == RouteKind::Negative &&
               negative_action == NegativeAction::NativelyForward;
    }
    bool should_send_map_request() const noexcept {
        return kind == RouteKind::Miss ||
               (kind == RouteKind::Negative &&
                negative_action == NegativeAction::SendMapRequest) ||
               kind == RouteKind::NoUsableRloc;
    }
};

struct HeaderBuildOptions {
    uint16_t source_map_version = 0;  // 0 -> leave Source field null
    uint32_t nonce = 0;
    bool force_nonce = false;         // use the Nonce interpretation even if
                                      // the entry carries a Map-Version
};

class LispForwarder {
public:
    LispForwarder() : cache_(default_clock()) {}
    explicit LispForwarder(std::shared_ptr<Clock> clock) : cache_(std::move(clock)) {}

    MapCache& cache() noexcept { return cache_; }
    const MapCache& cache() const noexcept { return cache_; }

    RlocSelector& selector() noexcept { return selector_; }
    const RlocSelector& selector() const noexcept { return selector_; }

    MapVersionMonitor& version_monitor() noexcept { return version_monitor_; }
    const MapVersionMonitor& version_monitor() const noexcept { return version_monitor_; }

    void set_clock(std::shared_ptr<Clock> clock) { cache_.set_clock(std::move(clock)); }

    // Core per-packet decision.  Uses the cache clock for TTL checks.
    RouteDecision route(const IpAddress& destination, const Flow& flow) const;
    RouteDecision route(const IpAddress& destination, const Flow& flow,
                        TimePoint now) const;

    // Builds the 8-byte LISP header for a Forward decision.  The Dest
    // Map-Version comes from the cache entry (V set when non-null); the
    // Locator-Status-Bits reflect the entry's probe state in RLOC order.
    LispHeader build_header(const RouteDecision& decision,
                            const HeaderBuildOptions& options = {}) const;

    // Feeds an observed peer Map-Version (e.g. decoded from a received
    // header) into the SMR monitor seeded from the cache entry version.
    VersionRelation observe_peer_version(const IpPrefix& prefix,
                                         uint16_t peer_version);

    // Marks an RLOC Up/Down in the cache and mirrors the change into the
    // standalone selector registry when it holds the same key.
    bool report_locator_probe(const IpPrefix& prefix, const IpAddress& rloc, bool up);

    std::vector<SmrRequest> take_pending_smr() {
        return version_monitor_.take_pending_smr();
    }

private:
    MapCache cache_;
    RlocSelector selector_;
    MapVersionMonitor version_monitor_;
};

}  // namespace lisp
