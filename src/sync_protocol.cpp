#include "drbdal/sync_protocol.hpp"

namespace drbdal {
namespace {

SyncPlan makePlan(SyncAction action, SyncDirection direction, bool blocked,
std::string reason) {
    SyncPlan plan;
    plan.action = action;
    plan.direction = direction;
    plan.blocked = blocked;
    plan.reason = std::move(reason);
    return plan;
}

bool shareHistoryGeneration(const UuidSet& local, const UuidSet& peer) {
    for (Uuid generation : local.history) {
        if (containsUuid(peer.history, generation)) {
            return true;
        }
    }
    return false;
}

}  // namespace

SyncPlan evaluateReconnect(const NodeState& local, const NodeState& peer) {
    // Both nodes promoted and diverged: classic dual-primary split-brain.
    if (local.role == NodeRole::Primary && peer.role == NodeRole::Primary &&
        local.uuids.current != peer.uuids.current) {
        return makePlan(SyncAction::SplitBrain, SyncDirection::Bidirectional,
                        true,
                        "both nodes primary with divergent current UUIDs");
    }

    // Case 1: same current generation.
    if (local.uuids.current == peer.uuids.current) {
        if (!local.isDirty() && !peer.isDirty()) {
            return makePlan(SyncAction::None, SyncDirection::None, false,
                            "equal current UUID, both bitmaps clean");
        }
        if (local.isDirty() && !peer.isDirty()) {
            return makePlan(SyncAction::IncrementalSync,
                            SyncDirection::LocalToPeer, false,
                            "local bitmap dirty, peer clean (forward sync)");
        }
        if (!local.isDirty() && peer.isDirty()) {
            return makePlan(SyncAction::IncrementalSync,
                            SyncDirection::PeerToLocal, false,
                            "peer bitmap dirty, local clean (reverse sync)");
        }
        return makePlan(SyncAction::SplitBrain, SyncDirection::Bidirectional,
                        true,
                        "equal current UUID but both bitmaps dirty");
    }

    // Case 2: one side's current generation is the other side's bitmap
    // generation. The dirty side is exactly one generation ahead, so its
    // out-of-sync bitmap drives an incremental resync.
    if (peer.uuids.current == local.uuids.bitmap) {
        if (local.role == NodeRole::Primary &&
            peer.role == NodeRole::Primary) {
            return makePlan(SyncAction::SplitBrain,
                            SyncDirection::Bidirectional, true,
                            "dual primary with single-generation divergence");
        }
        return makePlan(SyncAction::IncrementalSync,
                        SyncDirection::LocalToPeer, false,
                        "local current matches peer bitmap (forward sync)");
    }
    if (local.uuids.current == peer.uuids.bitmap) {
        if (local.role == NodeRole::Primary &&
            peer.role == NodeRole::Primary) {
            return makePlan(SyncAction::SplitBrain,
                            SyncDirection::Bidirectional, true,
                            "dual primary with single-generation divergence");
        }
        return makePlan(SyncAction::IncrementalSync,
                        SyncDirection::PeerToLocal, false,
                        "peer current matches local bitmap (reverse sync)");
    }

    // Case 3: shared history but separated by multiple generations.
    const bool shared_history =
        containsUuid(local.uuids.history, peer.uuids.current) ||
        containsUuid(peer.uuids.history, local.uuids.current) ||
        containsUuid(local.uuids.history, peer.uuids.bitmap) ||
        containsUuid(peer.uuids.history, local.uuids.bitmap) ||
        shareHistoryGeneration(local.uuids, peer.uuids);
    if (shared_history) {
        if (local.role == NodeRole::Primary &&
            peer.role == NodeRole::Primary) {
            return makePlan(SyncAction::SplitBrain,
                            SyncDirection::Bidirectional, true,
                            "dual primary with multi-generation divergence");
        }
        return makePlan(SyncAction::FullSync, SyncDirection::None, false,
                        "shared history but bitmap relationship lost");
    }

    // Case 4: no common generation at all.
    return makePlan(SyncAction::SplitBrain, SyncDirection::Bidirectional, true,
                    "no common UUID generation between nodes");
}

bool isBlocked(const SyncPlan& plan) noexcept {
    return plan.blocked;
}

}  // namespace drbdal
