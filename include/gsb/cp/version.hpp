#pragma once

#include <string>
#include <utility>

namespace gsb::cp {

// Compare two resourceVersion tokens in monotonic order.
//
// resourceVersion is opaque in the Kubernetes API, but every etcd-backed
// revision is a non-negative decimal counter. When both tokens are decimal
// strings they are compared numerically (so "10" is newer than "9"); other
// token encodings fall back to deterministic lexicographic order.
//
// Returns -1 when a is older than b, 0 when equal, +1 when newer.
int compareResourceVersion(const std::string& a, const std::string& b);

bool resourceVersionNewer(const std::string& candidate, const std::string& current);

// Stream-level monotonic high-water mark. A strictly older non-empty
// resourceVersion is rejected as a stale rollback; equal revisions are accepted
// (duplicate redelivery / idempotent replay); empty revisions pass through
// because an unversioned event cannot be ordered.
class VersionGuard {
public:
    VersionGuard() = default;
    explicit VersionGuard(std::string baseline) : high_water_(std::move(baseline)) {}

    const std::string& highWater() const noexcept { return high_water_; }

    // Replace the checkpoint with an authoritative value (fresh List snapshot).
    void reset(std::string resource_version) { high_water_ = std::move(resource_version); }

    // Returns true when the candidate is allowed to advance the stream. On
    // acceptance the high-water mark is updated to the candidate.
    bool accept(const std::string& candidate) {
        if (candidate.empty()) {
            return true;
        }
        if (high_water_.empty()) {
            high_water_ = candidate;
            return true;
        }
        if (compareResourceVersion(candidate, high_water_) < 0) {
            return false;
        }
        high_water_ = candidate;
        return true;
    }

private:
    std::string high_water_;
};

} // namespace gsb::cp
