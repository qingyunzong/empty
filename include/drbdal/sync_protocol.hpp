#pragma once

#include "drbdal/uuid.hpp"

#include <string>

namespace drbdal {

enum class SyncAction {
    None,            // identical, in-sync generations: nothing to transfer
    IncrementalSync, // merge out-of-sync bitmap of one side
    FullSync,        // no usable bitmap relationship: whole device resync
    SplitBrain,      // divergent writes on both sides; operation blocked
};

enum class SyncDirection {
    None,
    LocalToPeer,   // local is source
    PeerToLocal,   // peer is source (reverse sync)
    Bidirectional, // split-brain: would need writes from both sides
};

struct SyncPlan {
    SyncAction action = SyncAction::None;
    SyncDirection direction = SyncDirection::None;
    bool blocked = false;
    // Human-readable rationale, useful for embedded logging.
    std::string reason;
};

// Evaluates the reconnect/UUID-generation handshake between two nodes.
// `local` is the node running this decision; `peer` is the reconnected peer.
SyncPlan evaluateReconnect(const NodeState& local, const NodeState& peer);

bool isBlocked(const SyncPlan& plan) noexcept;

}  // namespace drbdal
