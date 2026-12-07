#include "trill/nickname_allocator.hpp"

#include <algorithm>
#include <map>

namespace trill {

namespace {

constexpr Nickname kDefaultPoolLow = 0x0001;
constexpr Nickname kDefaultPoolHigh = 0xFFBF;  // 0xFFC0..0xFFFF reserved.

}  // namespace

const char* toString(AllocationError error) noexcept {
    switch (error) {
        case AllocationError::kNone:
            return "none";
        case AllocationError::kReservedNickname:
            return "nickname is reserved or outside the pool";
        case AllocationError::kDuplicateSystemId:
            return "duplicate system id";
        case AllocationError::kPoolExhausted:
            return "nickname pool exhausted";
    }
    return "unknown allocation error";
}

NicknameAllocator::NicknameAllocator()
    : NicknameAllocator(kDefaultPoolLow, kDefaultPoolHigh) {}

NicknameAllocator::NicknameAllocator(Nickname poolLow, Nickname poolHigh) {
    setPool(poolLow, poolHigh);
}

void NicknameAllocator::reset() noexcept {
    claims_.clear();
    assignments_.clear();
}

void NicknameAllocator::setPool(Nickname poolLow, Nickname poolHigh) {
    poolLow_ = poolLow;
    poolHigh_ = poolHigh;
    assignments_.clear();
}

AllocationError NicknameAllocator::submitClaim(const NicknameClaim& claim) {
    if (isReservedNickname(claim.desiredNickname) ||
        claim.desiredNickname < poolLow_ ||
        claim.desiredNickname > poolHigh_) {
        return AllocationError::kReservedNickname;
    }

    auto existing =
        std::find_if(claims_.begin(), claims_.end(),
                     [&](const NicknameClaim& item) {
                         return compareSystemId(item.systemId, claim.systemId) == 0;
                     });
    if (existing != claims_.end()) {
        *existing = claim;
    } else {
        claims_.push_back(claim);
    }
    assignments_.clear();
    return AllocationError::kNone;
}

bool NicknameAllocator::claimBeats(const NicknameClaim& contender,
                                   const NicknameClaim& incumbent) {
    if (contender.priority != incumbent.priority) {
        return contender.priority > incumbent.priority;
    }
    return compareSystemId(contender.systemId, incumbent.systemId) > 0;
}

Nickname NicknameAllocator::findFreeNickname(
    const std::set<Nickname>& used) const {
    for (Nickname candidate = poolLow_; candidate <= poolHigh_; ++candidate) {
        if (isReservedNickname(candidate)) {
            continue;
        }
        if (used.find(candidate) == used.end()) {
            return candidate;
        }
        if (candidate == poolHigh_) {
            break;
        }
    }
    return 0;
}

AllocationResult NicknameAllocator::resolve() {
    AllocationResult result;
    assignments_.clear();

    // Pass 1: group every claim by the nickname it originally asks for and
    // arbitrate a winner per group using (priority, system-id), larger wins.
    std::map<Nickname, std::vector<NicknameClaim>> groups;
    for (const NicknameClaim& claim : claims_) {
        groups[claim.desiredNickname].push_back(claim);
    }

    std::set<Nickname> used;
    std::vector<NicknameClaim> winners;
    std::vector<NicknameClaim> relocated;

    for (auto& entry : groups) {
        std::vector<NicknameClaim>& contenders = entry.second;
        std::sort(contenders.begin(), contenders.end(),
                  [](const NicknameClaim& lhs, const NicknameClaim& rhs) {
                      return compareSystemId(lhs.systemId, rhs.systemId) < 0;
                  });

        NicknameClaim winner = contenders.front();
        for (const NicknameClaim& contender : contenders) {
            if (claimBeats(contender, winner)) {
                winner = contender;
            }
        }
        winners.push_back(winner);

        for (const NicknameClaim& loser : contenders) {
            if (compareSystemId(loser.systemId, winner.systemId) != 0) {
                relocated.push_back(loser);
            }
        }
    }

    // Pass 2: a winner keeps its claimed nickname unless a higher-priority
    // group (earlier/later in group order) already owns that nickname, in
    // which case it is relocated exactly like a loser.
    std::vector<NicknameAssignment> assignments;
    for (const NicknameClaim& winner : winners) {
        if (used.find(winner.desiredNickname) == used.end()) {
            used.insert(winner.desiredNickname);
            assignments.push_back({winner.systemId, winner.desiredNickname,
                                   winner.desiredNickname, false});
        } else {
            relocated.push_back(winner);
        }
    }

    // Every relocated RBridge deterministically takes the lowest free
    // nickname. Sorting by system ID makes the allocation independent of
    // input claim order.
    std::sort(relocated.begin(), relocated.end(),
              [](const NicknameClaim& lhs, const NicknameClaim& rhs) {
                  return compareSystemId(lhs.systemId, rhs.systemId) < 0;
              });
    for (const NicknameClaim& claim : relocated) {
        Nickname replacement = findFreeNickname(used);
        if (replacement == 0) {
            result.error = AllocationError::kPoolExhausted;
            return result;
        }
        used.insert(replacement);
        assignments.push_back(
            {claim.systemId, claim.desiredNickname, replacement, true});
    }

    std::sort(assignments.begin(), assignments.end(),
              [](const NicknameAssignment& lhs, const NicknameAssignment& rhs) {
                  return compareSystemId(lhs.systemId, rhs.systemId) < 0;
              });

    for (const NicknameAssignment& assignment : assignments) {
        assignments_[assignment.systemId] = assignment.assignedNickname;
    }
    result.error = AllocationError::kNone;
    result.assignments = std::move(assignments);
    return result;
}

Nickname NicknameAllocator::assignedNickname(
    const SystemId& systemId) const {
    auto found = assignments_.find(systemId);
    return found == assignments_.end() ? 0 : found->second;
}

bool NicknameAllocator::hasConflict(Nickname nickname) const {
    std::size_t count = 0;
    for (const NicknameClaim& claim : claims_) {
        if (claim.desiredNickname == nickname) {
            ++count;
        }
    }
    return count > 1;
}

}  // namespace trill
