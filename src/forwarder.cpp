#include "lisp/forwarder.hpp"

namespace lisp {

RouteDecision LispForwarder::route(const IpAddress& destination, const Flow& flow) const {
    return route(destination, flow, cache_.now());
}

RouteDecision LispForwarder::route(const IpAddress& destination, const Flow& flow,
                                   TimePoint now) const {
    RouteDecision decision;
    decision.destination = destination;
    decision.flow_hash = hash_flow(flow);

    const CacheEntry* entry = cache_.lookup(destination, now);
    if (entry == nullptr) {
        decision.kind = RouteKind::Miss;
        return decision;
    }

    decision.entry = entry;
    decision.prefix_text = entry->prefix.to_string();

    if (entry->negative) {
        decision.kind = RouteKind::Negative;
        decision.negative_action = entry->action;
        return decision;
    }

    const Locator* locator = RlocSelector::select_by_hash(entry->locators,
                                                           decision.flow_hash);
    if (locator == nullptr) {
        decision.kind = RouteKind::NoUsableRloc;
        return decision;
    }
    decision.kind = RouteKind::Forward;
    decision.locator = locator;
    return decision;
}

LispHeader LispForwarder::build_header(const RouteDecision& decision,
                                       const HeaderBuildOptions& options) const {
    LispHeader header;
    if (decision.kind != RouteKind::Forward || decision.entry == nullptr) {
        return header;
    }

    const CacheEntry& entry = *decision.entry;
    header.l = true;
    header.locator_status_bits = encode_locator_status_bits(entry.locators);

    bool have_version = entry.map_version != kMapVersionNull ||
                        options.source_map_version != kMapVersionNull;
    if (have_version && !options.force_nonce) {
        header.v = true;
        header.source_map_version =
            static_cast<uint16_t>(options.source_map_version & kMapVersionMask12);
        header.dest_map_version =
            static_cast<uint16_t>(entry.map_version & kMapVersionMask12);
    } else if (options.force_nonce || options.nonce != 0) {
        header.n = true;
        header.nonce = options.nonce & kNonceMask24;
    }
    return header;
}

VersionRelation LispForwarder::observe_peer_version(const IpPrefix& prefix,
                                                    uint16_t peer_version) {
    const CacheEntry* entry = cache_.find_exact(prefix);
    if (entry != nullptr && !version_monitor_.has_prefix(prefix.to_string())) {
        version_monitor_.set_cached_version(prefix.to_string(), entry->map_version);
    }
    return version_monitor_.observe(prefix.to_string(), peer_version);
}

bool LispForwarder::report_locator_probe(const IpPrefix& prefix,
                                          const IpAddress& rloc, bool up) {
    bool updated = cache_.set_locator_up(prefix, rloc, up);
    if (updated) {
        selector_.set_locator_up(prefix.to_string(), rloc, up);
    }
    return updated;
}

}  // namespace lisp
