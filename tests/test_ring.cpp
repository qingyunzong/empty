#include "erps/ring_sim.hpp"

#include "test_framework.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using namespace erps;

TimerConfig testTimers() {
    TimerConfig timers{};
    timers.hold_off_ms = 10;
    timers.guard_ms = 20;
    timers.wtr_ms = 100;
    timers.wtb_ms = 60;
    return timers;
}

NodeConfig nodeConfig(
    std::size_t index, RingRole role, Port rpl_port,
    std::uint32_t raps_interval_ms = 50) {
    NodeConfig config{};
    config.node_id = {0x02, 0x00, 0x00, 0x00, 0x00,
                      static_cast<std::uint8_t>(index + 1)};
    config.role = role;
    config.rpl_port = rpl_port;
    config.timers = testTimers();
    config.raps_interval_ms = raps_interval_ms;
    return config;
}

std::vector<NodeConfig> makeRing(
    std::size_t count, std::uint32_t interval = 50) {
    std::vector<NodeConfig> nodes;
    nodes.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (i == 0) {
            nodes.push_back(nodeConfig(i, RingRole::RplOwner, Port::East, interval));
        } else if (i == 1) {
            nodes.push_back(
                nodeConfig(i, RingRole::RplNeighbour, Port::West, interval));
        } else {
            nodes.push_back(nodeConfig(i, RingRole::Normal, Port::East, interval));
        }
    }
    return nodes;
}

void checkNoLoopEveryStep(RingSimulation& sim, std::uint64_t until_ms) {
    while (sim.now() <= until_ms) {
        sim.runUntil(sim.now());
        CHECK(!sim.hasDataLoop());
        CHECK(!sim.broadcastWouldStorm(0));
    }
}

void checkAllState(const RingSimulation& sim, State expected) {
    for (std::size_t i = 0; i < sim.size(); ++i) {
        CHECK_EQ(sim.engine(i).state(), expected);
    }
}

std::size_t countState(const RingSimulation& sim, State expected) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < sim.size(); ++i) {
        if (sim.engine(i).state() == expected) {
            ++count;
        }
    }
    return count;
}

}  // namespace

TEST_CASE(ring4_single_fibre_break_and_revertive_recovery) {
    RingSimulation sim(makeRing(4));
    sim.start();
    checkNoLoopEveryStep(sim, 150);
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());
    CHECK_EQ(sim.activeDataLinkCount(), 3u);
    CHECK(sim.engine(0).isPortBlocked(Port::East));
    CHECK(sim.engine(1).isPortBlocked(Port::West));
    CHECK_EQ(sim.totalFdbFlushes(), 0u);

    sim.failLink(2);  // Between nodes 2 and 3.
    checkNoLoopEveryStep(sim, 300);
    CHECK_EQ(countState(sim, State::Protection), 4u);
    CHECK(sim.allNodesConnected());
    CHECK_EQ(sim.activeDataLinkCount(), 3u);
    CHECK(sim.engine(2).isPortBlocked(Port::East));
    CHECK(sim.engine(3).isPortBlocked(Port::West));
    CHECK(!sim.engine(0).isPortBlocked(Port::East));
    CHECK(!sim.engine(1).isPortBlocked(Port::West));
    CHECK(sim.totalFdbFlushes() > 0u);

    const std::uint32_t flushes_before = sim.totalFdbFlushes();
    sim.restoreLink(2);
    checkNoLoopEveryStep(sim, 450);
    CHECK_EQ(countState(sim, State::Pending), 0u);
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());
    CHECK_EQ(sim.activeDataLinkCount(), 3u);
    CHECK(sim.engine(0).isPortBlocked(Port::East));
    CHECK(sim.engine(1).isPortBlocked(Port::West));
    CHECK(!sim.engine(2).isPortBlocked(Port::East));
    CHECK(!sim.engine(3).isPortBlocked(Port::West));
    CHECK(sim.totalFdbFlushes() > flushes_before);
}

TEST_CASE(ring4_failure_on_rpl_recovery) {
    RingSimulation sim(makeRing(4));
    sim.start();
    checkNoLoopEveryStep(sim, 100);
    CHECK(sim.allNodesConnected());

    sim.failLink(0);  // The RPL itself.
    checkNoLoopEveryStep(sim, 250);
    CHECK_EQ(countState(sim, State::Protection), 4u);
    CHECK(sim.allNodesConnected());
    CHECK(sim.engine(0).isPortBlocked(Port::East));
    CHECK(sim.engine(1).isPortBlocked(Port::West));

    sim.restoreLink(0);
    checkNoLoopEveryStep(sim, 400);
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());
    CHECK(sim.engine(0).isPortBlocked(Port::East));
    CHECK(sim.engine(1).isPortBlocked(Port::West));
}

TEST_CASE(ring4_forced_switch_preempts_protection_then_returns_to_sf) {
    RingSimulation sim(makeRing(4));
    sim.start();
    checkNoLoopEveryStep(sim, 100);
    CHECK(sim.allNodesConnected());

    sim.failLink(2);  // Nodes 2-3, so nodes 2 and 3 report local SF.
    checkNoLoopEveryStep(sim, 200);
    CHECK_EQ(countState(sim, State::Protection), 4u);

    // FS at node 1 outranks the remote/local SF on every node.
    sim.command(1, Command::ForcedSwitch, Port::East);
    checkNoLoopEveryStep(sim, 300);
    CHECK_EQ(countState(sim, State::ForcedSwitch), 4u);
    CHECK(sim.engine(1).isPortBlocked(Port::East));
    CHECK(sim.engine(2).isPortBlocked(Port::East));   // local SF stays blocked
    CHECK(sim.engine(3).isPortBlocked(Port::West));   // local SF stays blocked
    CHECK(!sim.hasDataLoop());

    // Clearing FS falls back to the still-active SF protection state.
    sim.command(1, Command::Clear);
    checkNoLoopEveryStep(sim, 400);
    CHECK_EQ(countState(sim, State::Protection), 4u);
    CHECK(sim.allNodesConnected());

    sim.restoreLink(2);
    checkNoLoopEveryStep(sim, 560);
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());
    CHECK(sim.engine(0).isPortBlocked(Port::East));
    CHECK(sim.engine(1).isPortBlocked(Port::West));
}

TEST_CASE(ring5_forced_switch_preempts_and_reverts) {
    RingSimulation sim(makeRing(5));
    sim.start();
    checkNoLoopEveryStep(sim, 120);
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());

    // Node 3 forces its West port (link 2, between nodes 2 and 3) down.
    sim.command(3, Command::ForcedSwitch, Port::West);
    checkNoLoopEveryStep(sim, 220);
    CHECK_EQ(countState(sim, State::ForcedSwitch), 5u);
    CHECK(sim.allNodesConnected());
    CHECK(sim.engine(3).isPortBlocked(Port::West));
    CHECK(!sim.engine(3).isPortBlocked(Port::East));
    CHECK(!sim.engine(0).isPortBlocked(Port::East));
    CHECK(!sim.engine(1).isPortBlocked(Port::West));

    const std::uint32_t flushes_before = sim.totalFdbFlushes();
    sim.command(3, Command::Clear);
    checkNoLoopEveryStep(sim, 250);
    CHECK_EQ(countState(sim, State::ForcedSwitch), 0u);
    CHECK(sim.engine(3).isPortBlocked(Port::West));  // held until NR-RB
    CHECK(sim.allNodesConnected());

    checkNoLoopEveryStep(sim, 320);
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());
    CHECK(!sim.engine(3).isPortBlocked(Port::West));
    CHECK(sim.engine(0).isPortBlocked(Port::East));
    CHECK(sim.totalFdbFlushes() > flushes_before);
}

TEST_CASE(ring6_single_break_stays_loop_free_while_switching) {
    RingSimulation sim(makeRing(6));
    sim.start();
    checkNoLoopEveryStep(sim, 150);
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());
    CHECK_EQ(sim.activeDataLinkCount(), 5u);

    sim.failLink(4);  // Between nodes 4 and 5.
    checkNoLoopEveryStep(sim, 300);
    CHECK_EQ(countState(sim, State::Protection), 6u);
    CHECK(sim.allNodesConnected());
    CHECK_EQ(sim.activeDataLinkCount(), 5u);
    CHECK(sim.engine(4).isPortBlocked(Port::East));
    CHECK(sim.engine(5).isPortBlocked(Port::West));

    sim.restoreLink(4);
    checkNoLoopEveryStep(sim, 500);
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());
    CHECK_EQ(sim.activeDataLinkCount(), 5u);
    CHECK(sim.engine(0).isPortBlocked(Port::East));
    CHECK(sim.engine(1).isPortBlocked(Port::West));
    CHECK(!sim.engine(4).isPortBlocked(Port::East));
    CHECK(!sim.engine(5).isPortBlocked(Port::West));
}

TEST_CASE(ring5_double_break_has_no_loop_and_recovers_after_sequential_repair) {
    RingSimulation sim(makeRing(5));
    sim.start();
    checkNoLoopEveryStep(sim, 100);
    CHECK(sim.allNodesConnected());

    sim.failLink(1);  // Nodes 1-2.
    sim.failLink(2);  // Nodes 2-3.
    checkNoLoopEveryStep(sim, 200);
    CHECK(!sim.hasDataLoop());
    CHECK(!sim.allNodesConnected());
    CHECK_EQ(sim.reachableNodeCount(0), 4u);  // Nodes 0, 1, 3, 4.
    CHECK_EQ(sim.reachableNodeCount(2), 1u);  // Node 2 is isolated.
    CHECK_EQ(countState(sim, State::Protection), 5u);

    sim.restoreLink(1);
    checkNoLoopEveryStep(sim, 260);
    CHECK(!sim.hasDataLoop());
    CHECK(!sim.allNodesConnected());
    CHECK_EQ(sim.reachableNodeCount(2), 1u);

    sim.restoreLink(2);
    checkNoLoopEveryStep(sim, 450);
    CHECK(!sim.hasDataLoop());
    checkAllState(sim, State::Idle);
    CHECK(sim.allNodesConnected());
    CHECK_EQ(sim.activeDataLinkCount(), 4u);
    CHECK(sim.engine(0).isPortBlocked(Port::East));
    CHECK(sim.engine(1).isPortBlocked(Port::West));
}

TEST_CASE(ring6_responds_to_remote_raps_without_forwarding_loop) {
    RingSimulation sim(makeRing(6));
    sim.start();
    checkNoLoopEveryStep(sim, 100);
    CHECK(sim.allNodesConnected());

    sim.failLink(2);
    checkNoLoopEveryStep(sim, 200);
    CHECK_EQ(countState(sim, State::Protection), 6u);

    CHECK(sim.stats().raps_generated > 0u);
    CHECK(sim.stats().raps_delivered > 0u);
    CHECK(!sim.transitions().empty());

    // A broadcast on the protected ring must reach every node exactly once.
    CHECK_EQ(sim.reachableNodeCount(0), 6u);
    CHECK(!sim.broadcastWouldStorm(0));
}
