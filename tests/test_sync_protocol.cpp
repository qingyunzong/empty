#include "test_framework.hpp"

#include "drbdal/sync_protocol.hpp"
#include "drbdal/uuid.hpp"

namespace {

drbdal::NodeState makeNode(drbdal::NodeRole role, drbdal::Uuid current,
                           drbdal::Uuid bitmap = drbdal::kZeroUuid,
                           std::vector<drbdal::Uuid> history = {}) {
    drbdal::NodeState node;
    node.role = role;
    node.uuids.current = current;
    node.uuids.bitmap = bitmap;
    node.uuids.history = std::move(history);
    return node;
}

}  // namespace

TEST_CASE(uuid_generation_rollover_keeps_history_chain) {
    drbdal::SequenceUuidGenerator generator(100u);
    drbdal::NodeState node = makeNode(drbdal::NodeRole::Primary, 0u);
    const drbdal::Uuid g1 = node.beginNewGeneration(generator);
    CHECK_EQ(node.uuids.current, g1);
    CHECK_EQ(node.uuids.bitmap, 0u);
    CHECK_TRUE(node.uuids.history.empty());

    const drbdal::Uuid g2 = node.beginNewGeneration(generator);
    CHECK_EQ(node.uuids.current, g2);
    CHECK_EQ(node.uuids.bitmap, g1);

    const drbdal::Uuid g3 = node.beginNewGeneration(generator);
    CHECK_EQ(node.uuids.current, g3);
    CHECK_EQ(node.uuids.bitmap, g2);
    CHECK_EQ(node.uuids.history.size(), 1u);
    CHECK_EQ(node.uuids.history[0], g1);
}

TEST_CASE(sync_no_diff_when_generations_equal_and_clean) {
    drbdal::NodeState local = makeNode(drbdal::NodeRole::Primary, 42u);
    drbdal::NodeState peer = makeNode(drbdal::NodeRole::Secondary, 42u);
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::None);
    CHECK_EQ(plan.direction, drbdal::SyncDirection::None);
    CHECK_FALSE(drbdal::isBlocked(plan));
}

TEST_CASE(sync_incremental_forward_from_dirty_primary) {
    drbdal::NodeState local =
        makeNode(drbdal::NodeRole::Primary, 42u, 41u);
    drbdal::NodeState peer =
        makeNode(drbdal::NodeRole::Secondary, 42u);
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::IncrementalSync);
    CHECK_EQ(plan.direction, drbdal::SyncDirection::LocalToPeer);
    CHECK_FALSE(plan.blocked);
}

TEST_CASE(sync_incremental_reverse_when_peer_is_ahead) {
    // Peer rolled one generation ahead while local stayed on the old
    // generation: peer current == local bitmap generation.
    drbdal::NodeState local =
        makeNode(drbdal::NodeRole::Secondary, 41u);
    drbdal::NodeState peer =
        makeNode(drbdal::NodeRole::Primary, 42u);
    // local current (41) == peer bitmap (41): peer is one generation ahead.
    peer.uuids.bitmap = 41u;
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::IncrementalSync);
    CHECK_EQ(plan.direction, drbdal::SyncDirection::PeerToLocal);
    CHECK_FALSE(plan.blocked);
}

TEST_CASE(sync_single_generation_bitmap_relationship) {
    // Local current is the peer's bitmap generation: local is one ahead.
    drbdal::NodeState local =
        makeNode(drbdal::NodeRole::Primary, 10u, 9u);
    drbdal::NodeState peer =
        makeNode(drbdal::NodeRole::Secondary, 9u, 10u, {8u});
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::IncrementalSync);
    CHECK_EQ(plan.direction, drbdal::SyncDirection::LocalToPeer);
}

TEST_CASE(sync_full_resync_when_only_history_is_shared) {
    drbdal::NodeState local =
        makeNode(drbdal::NodeRole::Primary, 30u, 29u, {28u, 7u});
    drbdal::NodeState peer =
        makeNode(drbdal::NodeRole::Secondary, 20u, 19u, {7u, 6u});
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::FullSync);
    CHECK_EQ(plan.direction, drbdal::SyncDirection::None);
    CHECK_FALSE(plan.blocked);
}

TEST_CASE(split_brain_dual_primary_divergent_current) {
    drbdal::NodeState local =
        makeNode(drbdal::NodeRole::Primary, 30u, 29u, {28u});
    drbdal::NodeState peer =
        makeNode(drbdal::NodeRole::Primary, 40u, 29u, {28u});
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::SplitBrain);
    CHECK_TRUE(drbdal::isBlocked(plan));
    CHECK_EQ(plan.direction, drbdal::SyncDirection::Bidirectional);
}

TEST_CASE(split_brain_both_dirty_on_same_current_uuid) {
    drbdal::NodeState local =
        makeNode(drbdal::NodeRole::Primary, 42u, 41u);
    drbdal::NodeState peer =
        makeNode(drbdal::NodeRole::Secondary, 42u, 40u);
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::SplitBrain);
    CHECK_TRUE(plan.blocked);
}

TEST_CASE(split_brain_when_no_generation_in_common) {
    drbdal::NodeState local =
        makeNode(drbdal::NodeRole::Primary, 30u, 29u, {28u});
    drbdal::NodeState peer =
        makeNode(drbdal::NodeRole::Secondary, 90u, 89u, {88u});
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::SplitBrain);
    CHECK_TRUE(plan.blocked);
}

TEST_CASE(split_brain_dual_primary_single_generation_gap) {
    drbdal::NodeState local =
        makeNode(drbdal::NodeRole::Primary, 10u, 9u);
    drbdal::NodeState peer =
        makeNode(drbdal::NodeRole::Primary, 9u, 10u, {8u});
    drbdal::SyncPlan plan = drbdal::evaluateReconnect(local, peer);
    CHECK_EQ(plan.action, drbdal::SyncAction::SplitBrain);
    CHECK_TRUE(plan.blocked);
}
