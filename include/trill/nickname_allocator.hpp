#pragma once

#include <map>
#include <set>
#include <vector>

#include "trill/common.hpp"

namespace trill {

// A single RBridge's claim for a nickname, carrying the tie-break fields
// advertised in its nickname sub-TLVs (RFC 6325 Section 3.7).
struct NicknameClaim {
    SystemId systemId{};
    Nickname desiredNickname = 0;
    std::uint8_t priority = 0;  // Nickname priority; higher is better.
};

// Final assignment produced for one RBridge after conflict arbitration.
struct NicknameAssignment {
    SystemId systemId{};
    Nickname originalNickname = 0;  // What the RBridge originally claimed.
    Nickname assignedNickname = 0;  // What it ends up using.
    bool relocated = false;         // True when it lost a conflict and moved.
};

enum class AllocationError {
    kNone,
    kReservedNickname,
    kDuplicateSystemId,
    kPoolExhausted,
};

const char* toString(AllocationError error) noexcept;

struct AllocationResult {
    AllocationError error = AllocationError::kNone;
    std::vector<NicknameAssignment> assignments;
};

// Resolves nickname claims across an RBridge campus. Conflicts are arbitrated
// by (priority, system-id) lexicographic order, both "larger wins". A loser
// deterministically picks the lowest free nickname in the configured pool.
class NicknameAllocator {
public:
    NicknameAllocator();
    NicknameAllocator(Nickname poolLow, Nickname poolHigh);

    void reset() noexcept;
    void setPool(Nickname poolLow, Nickname poolHigh);

    Nickname poolLow() const noexcept { return poolLow_; }
    Nickname poolHigh() const noexcept { return poolHigh_; }

    // Adds or replaces the claim made by `systemId`.
    AllocationError submitClaim(const NicknameClaim& claim);

    // Re-runs arbitration over every submitted claim and returns the result.
    // Existing assignments are rebuilt from scratch on every call.
    AllocationResult resolve();

    // Convenience lookup of the currently assigned nickname for a system ID.
    // Returns 0 when the system ID is unknown.
    Nickname assignedNickname(const SystemId& systemId) const;

    // True when two distinct system IDs currently share an original nickname.
    bool hasConflict(Nickname nickname) const;

private:
    std::vector<NicknameClaim> claims_;
    std::map<SystemId, Nickname> assignments_;
    Nickname poolLow_;
    Nickname poolHigh_;

    Nickname findFreeNickname(const std::set<Nickname>& used) const;
    static bool claimBeats(const NicknameClaim& contender,
                           const NicknameClaim& incumbent);
};

}  // namespace trill
