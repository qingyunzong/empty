#include "lisp/version.hpp"

namespace lisp {

bool map_version_enabled(uint16_t version) noexcept {
    return version != kMapVersionNull;
}

bool map_version_is_newer(uint16_t candidate, uint16_t base) noexcept {
    if (candidate == base) return false;

    // Direct translation of the RFC 6834 / RFC 9302 ordered steps for N=12:
    //   V2 > V1 iff (V2 > V1 and (V2-V1) <= 2048)
    //            or (V1 > V2 and (V1-V2) > 2048)
    if (candidate > base) {
        return static_cast<uint32_t>(candidate - base) <= kMapVersionHalfCircle;
    }
    return static_cast<uint32_t>(base - candidate) > kMapVersionHalfCircle;
}

int map_version_compare(uint16_t a, uint16_t b) noexcept {
    if (a == b) return 0;
    if (map_version_is_newer(a, b)) return 1;
    return -1;
}

uint16_t next_map_version(uint16_t current) noexcept {
    if (current == kMapVersionNull) return 1;
    uint16_t wrapped = static_cast<uint16_t>((static_cast<uint32_t>(current) + 1) &
                                              (kMapVersionModulo - 1));
    return wrapped == kMapVersionNull ? 1 : wrapped;
}

bool sender_cache_is_stale(uint16_t header_version,
                           uint16_t authoritative_version) noexcept {
    if (!map_version_enabled(header_version) ||
        !map_version_enabled(authoritative_version)) {
        return false;
    }
    // The local authoritative mapping is newer than the version the sender
    // carried in the header -> the sender's Map-Cache copy is stale.
    return map_version_is_newer(authoritative_version, header_version);
}

VersionRelation evaluate_versions(uint16_t observed, uint16_t current) noexcept {
    if (!map_version_enabled(observed) || !map_version_enabled(current)) {
        return VersionRelation::Disabled;
    }
    if (observed == current) return VersionRelation::Equal;
    return map_version_is_newer(observed, current) ? VersionRelation::ObservedNewer
                                                  : VersionRelation::ObservedOlder;
}

void MapVersionMonitor::set_cached_version(const std::string& prefix, uint16_t version) {
    cached_[prefix] = version;
}

uint16_t MapVersionMonitor::cached_version(const std::string& prefix) const {
    auto it = cached_.find(prefix);
    return it == cached_.end() ? kMapVersionNull : it->second;
}

bool MapVersionMonitor::has_prefix(const std::string& prefix) const {
    return cached_.find(prefix) != cached_.end();
}

VersionRelation MapVersionMonitor::observe(const std::string& prefix, uint16_t observed) {
    uint16_t current = cached_version(prefix);
    VersionRelation relation = evaluate_versions(observed, current);
    if (relation == VersionRelation::ObservedNewer) {
        SmrRequest request;
        request.prefix = prefix;
        request.cached_version = current;
        request.observed_version = observed;
        request.reason = "peer Map-Version is newer under RFC 6834 circular order";
        pending_.push_back(std::move(request));
    }
    return relation;
}

std::vector<SmrRequest> MapVersionMonitor::take_pending_smr() {
    std::vector<SmrRequest> drained;
    drained.swap(pending_);
    return drained;
}

void MapVersionMonitor::clear() {
    cached_.clear();
    pending_.clear();
}

}  // namespace lisp
