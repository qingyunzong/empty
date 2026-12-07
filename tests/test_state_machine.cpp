#include "erps/state_machine.hpp"

#include "test_framework.hpp"

#include <array>
#include <cstddef>

namespace {

using namespace erps;

constexpr MacAddress kSelf = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
constexpr MacAddress kRemote = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02};

NodeConfig makeConfig(RingRole role, Port rpl_port = Port::East) {
    NodeConfig config{};
    config.node_id = kSelf;
    config.role = role;
    config.rpl_port = rpl_port;
    config.raps_interval_ms = 1000;
    config.timers.hold_off_ms = 0;
    config.timers.guard_ms = 20;
    config.timers.wtr_ms = 100;
    config.timers.wtb_ms = 60;
    return config;
}

RapsPdu makeRaps(Request request, bool rb = false, bool dnf = false) {
    RapsPdu pdu{};
    pdu.version = kRapsVersionV2;
    pdu.request = request;
    pdu.rb = rb;
    pdu.dnf = dnf;
    pdu.node_id = kRemote;
    return pdu;
}

bool hasTransmit(const Actions& actions, Request request) {
    for (std::size_t i = 0; i < actions.count; ++i) {
        const Action& action = actions[i];
        if (action.kind == ActionKind::Transmit && action.pdu.request == request) {
            return true;
        }
    }
    return false;
}

bool hasTransmitRb(const Actions& actions, Request request, bool rb) {
    for (std::size_t i = 0; i < actions.count; ++i) {
        const Action& action = actions[i];
        if (action.kind == ActionKind::Transmit &&
            action.pdu.request == request && action.pdu.rb == rb) {
            return true;
        }
    }
    return false;
}

bool hasFlush(const Actions& actions) {
    for (std::size_t i = 0; i < actions.count; ++i) {
        if (actions[i].kind == ActionKind::FlushFdb) {
            return true;
        }
    }
    return false;
}

bool hasPortAction(const Actions& actions, ActionKind kind, Port port) {
    for (std::size_t i = 0; i < actions.count; ++i) {
        if (actions[i].kind == kind && actions[i].port == port) {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST_CASE(priority_table_matches_g8032_order) {
    const std::array<RequestClass, 11> table = {
        RequestClass::Clear,
        RequestClass::ForcedSwitch,
        RequestClass::RapsForcedSwitch,
        RequestClass::LocalSignalFail,
        RequestClass::LocalClearSignalFail,
        RequestClass::RapsSignalFail,
        RequestClass::RapsManualSwitch,
        RequestClass::ManualSwitch,
        RequestClass::TimerExpiry,
        RequestClass::RapsNoRequestRplBlocked,
        RequestClass::RapsNoRequest};

    for (std::size_t i = 0; i + 1 < table.size(); ++i) {
        CHECK(priorityOf(table[i]) < priorityOf(table[i + 1]));
    }
    for (RequestClass request : table) {
        CHECK(toString(request) != nullptr);
    }
}

TEST_CASE(initial_owner_neighbour_and_normal_port_state) {
    {
        Engine owner(makeConfig(RingRole::RplOwner, Port::East), 0);
        const Actions actions = owner.start(0);
        CHECK_EQ(owner.state(), State::Idle);
        CHECK(owner.isPortBlocked(Port::East));
        CHECK(!owner.isPortBlocked(Port::West));
        CHECK(hasPortAction(actions, ActionKind::BlockPort, Port::East));
        CHECK(hasTransmitRb(actions, Request::Nr, true));
    }
    {
        Engine neighbour(makeConfig(RingRole::RplNeighbour, Port::West), 0);
        const Actions actions = neighbour.start(0);
        CHECK_EQ(neighbour.state(), State::Idle);
        CHECK(neighbour.isPortBlocked(Port::West));
        CHECK(hasPortAction(actions, ActionKind::BlockPort, Port::West));
        CHECK(hasTransmitRb(actions, Request::Nr, false));
    }
    {
        Engine normal(makeConfig(RingRole::Normal), 0);
        const Actions actions = normal.start(0);
        CHECK_EQ(normal.state(), State::Idle);
        CHECK_EQ(normal.blockedPortMask(), 0);
        CHECK(!hasPortAction(actions, ActionKind::BlockPort, Port::East));
        CHECK(!hasPortAction(actions, ActionKind::BlockPort, Port::West));
    }
}

TEST_CASE(holdoff_delays_sf_signalling_and_fdb_flush) {
    NodeConfig config = makeConfig(RingRole::Normal);
    config.timers.hold_off_ms = 10;
    Engine engine(config, 0);
    engine.start(0);

    const Actions failure = engine.onLocalFailure(Port::East, 100);
    CHECK_EQ(engine.state(), State::Protection);
    CHECK(engine.isPortBlocked(Port::East));
    CHECK(!hasTransmit(failure, Request::Sf));
    CHECK(!hasFlush(failure));
    CHECK_EQ(engine.fdbFlushCount(), 0u);

    const Actions before = engine.onTick(109);
    CHECK(!hasTransmit(before, Request::Sf));
    CHECK_EQ(engine.fdbFlushCount(), 0u);

    const Actions expiry = engine.onTick(110);
    CHECK(hasTransmit(expiry, Request::Sf));
    CHECK(hasFlush(expiry));
    CHECK_EQ(engine.fdbFlushCount(), 1u);
}

TEST_CASE(local_sf_clear_before_holdoff_reports_nothing) {
    NodeConfig config = makeConfig(RingRole::Normal);
    config.timers.hold_off_ms = 20;
    Engine engine(config, 0);
    engine.start(0);

    engine.onLocalFailure(Port::East, 10);
    const Actions cleared = engine.onLocalFailureClear(Port::East, 15);
    CHECK_EQ(engine.state(), State::Idle);
    CHECK(!engine.isPortBlocked(Port::East));
    CHECK(!hasTransmit(cleared, Request::Sf));
    CHECK(!hasFlush(cleared));
    CHECK_EQ(engine.fdbFlushCount(), 0u);
    CHECK(!engine.timerRunning(TimerId::HoldOff));
}

TEST_CASE(remote_sf_opens_rpl_and_wtr_restores_it) {
    Engine engine(makeConfig(RingRole::RplOwner, Port::East), 0);
    engine.start(0);

    const Actions sf = engine.onRaps(makeRaps(Request::Sf), Port::West, 10);
    CHECK_EQ(engine.state(), State::Protection);
    CHECK(!engine.isPortBlocked(Port::East));
    CHECK(hasPortAction(sf, ActionKind::UnblockPort, Port::East));
    CHECK(hasFlush(sf));
    CHECK(hasTransmit(sf, Request::Sf));

    const Actions nr = engine.onRaps(makeRaps(Request::Nr), Port::West, 20);
    CHECK_EQ(engine.state(), State::Pending);
    CHECK(engine.timerRunning(TimerId::Wtr));
    CHECK(hasTransmit(nr, Request::Nr));
    CHECK(!engine.isPortBlocked(Port::East));

    engine.onTick(119);
    CHECK_EQ(engine.state(), State::Pending);
    CHECK(!engine.isPortBlocked(Port::East));

    const Actions expiry = engine.onTick(120);
    CHECK_EQ(engine.state(), State::Idle);
    CHECK(engine.isPortBlocked(Port::East));
    CHECK(hasPortAction(expiry, ActionKind::BlockPort, Port::East));
    CHECK(hasTransmitRb(expiry, Request::Nr, true));
    CHECK(hasFlush(expiry));
    CHECK(!engine.timerRunning(TimerId::Wtr));
}

TEST_CASE(wtr_is_cancelled_by_a_new_remote_sf) {
    Engine engine(makeConfig(RingRole::RplOwner, Port::East), 0);
    engine.start(0);
    engine.onRaps(makeRaps(Request::Sf), Port::West, 10);
    engine.onRaps(makeRaps(Request::Nr), Port::West, 20);
    CHECK(engine.timerRunning(TimerId::Wtr));
    CHECK_EQ(engine.state(), State::Pending);

    engine.onRaps(makeRaps(Request::Sf), Port::West, 50);
    CHECK(!engine.timerRunning(TimerId::Wtr));
    CHECK_EQ(engine.state(), State::Protection);
}

TEST_CASE(clear_command_expedites_wtr) {
    Engine engine(makeConfig(RingRole::RplOwner, Port::East), 0);
    engine.start(0);
    engine.onRaps(makeRaps(Request::Sf), Port::West, 10);
    engine.onRaps(makeRaps(Request::Nr), Port::West, 20);
    CHECK(engine.timerRunning(TimerId::Wtr));

    const Actions cleared = engine.onCommand(Command::Clear, 30);
    CHECK_EQ(engine.state(), State::Idle);
    CHECK(!engine.timerRunning(TimerId::Wtr));
    CHECK(engine.isPortBlocked(Port::East));
    CHECK(hasTransmitRb(cleared, Request::Nr, true));
    CHECK(hasFlush(cleared));
}

TEST_CASE(nr_rb_does_not_preempt_running_wtr) {
    Engine engine(makeConfig(RingRole::RplOwner, Port::East), 0);
    engine.start(0);
    engine.onRaps(makeRaps(Request::Sf), Port::West, 10);
    engine.onRaps(makeRaps(Request::Nr), Port::West, 20);
    CHECK(engine.timerRunning(TimerId::Wtr));
    const std::uint32_t flushes_before = engine.fdbFlushCount();

    engine.onRaps(makeRaps(Request::Nr, true, false), Port::West, 50);
    CHECK_EQ(engine.state(), State::Pending);
    CHECK(!engine.isPortBlocked(Port::East));
    CHECK_EQ(engine.fdbFlushCount(), flushes_before);

    const Actions expiry = engine.onTick(120);
    CHECK_EQ(engine.state(), State::Idle);
    CHECK(hasFlush(expiry));
}

TEST_CASE(guard_ignores_stale_sf_then_accepts_new_sf) {
    Engine engine(makeConfig(RingRole::Normal), 0);
    engine.start(0);

    engine.onRaps(makeRaps(Request::Sf), Port::West, 10);
    CHECK_EQ(engine.state(), State::Protection);
    engine.onRaps(makeRaps(Request::Nr), Port::West, 20);
    CHECK_EQ(engine.state(), State::Pending);
    CHECK(engine.timerRunning(TimerId::Guard));

    const Actions stale = engine.onRaps(makeRaps(Request::Sf), Port::West, 30);
    CHECK_EQ(engine.state(), State::Pending);
    CHECK(stale.empty());
    CHECK(!engine.lastRemote(Port::West).valid ||
          engine.lastRemote(Port::West).request == Request::Nr);

    engine.onRaps(makeRaps(Request::Sf), Port::West, 45);
    CHECK_EQ(engine.state(), State::Protection);
}

TEST_CASE(fs_preempts_sf_and_ms_does_not_preempt_fs) {
    Engine engine(makeConfig(RingRole::Normal), 0);
    engine.start(0);

    engine.onLocalFailure(Port::East, 10);
    CHECK_EQ(engine.state(), State::Protection);
    CHECK(engine.isPortBlocked(Port::East));

    engine.onRaps(makeRaps(Request::Fs), Port::West, 20);
    CHECK_EQ(engine.state(), State::ForcedSwitch);
    CHECK(engine.isPortBlocked(Port::East));

    engine.onRaps(makeRaps(Request::Ms), Port::East, 30);
    CHECK_EQ(engine.state(), State::ForcedSwitch);

    engine.onRaps(makeRaps(Request::Nr), Port::West, 40);
    CHECK_EQ(engine.state(), State::Protection);
}

TEST_CASE(local_fs_beats_remote_ms_and_remote_fs_beats_local_ms) {
    Engine engine(makeConfig(RingRole::Normal), 0);
    engine.start(0);

    engine.onCommand(Command::ForcedSwitch, Port::East, 10);
    CHECK_EQ(engine.state(), State::ForcedSwitch);
    CHECK(engine.isPortBlocked(Port::East));

    engine.onRaps(makeRaps(Request::Ms), Port::West, 20);
    CHECK_EQ(engine.state(), State::ForcedSwitch);

    engine.onCommand(Command::Clear, 30);
    CHECK_EQ(engine.state(), State::ManualSwitch);
    CHECK(!engine.isPortBlocked(Port::West));  // remote MS does not block us
    CHECK(!engine.isPortBlocked(Port::East));

    Engine other(makeConfig(RingRole::Normal), 0);
    other.start(0);
    other.onRaps(makeRaps(Request::Fs), Port::West, 10);
    CHECK_EQ(other.state(), State::ForcedSwitch);
    other.onCommand(Command::ManualSwitch, Port::East, 20);
    CHECK_EQ(other.state(), State::ForcedSwitch);
    other.onRaps(makeRaps(Request::Nr), Port::West, 40);
    CHECK_EQ(other.state(), State::ManualSwitch);
    CHECK(other.isPortBlocked(Port::East));
}

TEST_CASE(manual_switch_clear_uses_wtb_before_reblocking_rpl) {
    Engine engine(makeConfig(RingRole::RplOwner, Port::East), 0);
    engine.start(0);

    const Actions forced = engine.onCommand(Command::ForcedSwitch, Port::West, 10);
    CHECK_EQ(engine.state(), State::ForcedSwitch);
    CHECK(engine.isPortBlocked(Port::West));
    CHECK(!engine.isPortBlocked(Port::East));
    CHECK(hasFlush(forced));

    const Actions cleared = engine.onCommand(Command::Clear, 20);
    CHECK_EQ(engine.state(), State::Pending);
    CHECK(engine.timerRunning(TimerId::Wtb));
    CHECK(engine.isPortBlocked(Port::West));
    CHECK(!engine.isPortBlocked(Port::East));
    CHECK(hasTransmit(cleared, Request::Nr));

    engine.onTick(79);
    CHECK_EQ(engine.state(), State::Pending);
    CHECK(engine.isPortBlocked(Port::West));

    const Actions expiry = engine.onTick(80);
    CHECK_EQ(engine.state(), State::Idle);
    CHECK(engine.isPortBlocked(Port::East));
    CHECK(!engine.isPortBlocked(Port::West));
    CHECK(hasTransmitRb(expiry, Request::Nr, true));
    CHECK(hasFlush(expiry));
}

TEST_CASE(neighbour_blocks_rpl_on_nr_rb_and_honours_dnf) {
    {
        Engine engine(makeConfig(RingRole::RplNeighbour, Port::West), 0);
        engine.start(0);
        engine.onRaps(makeRaps(Request::Fs), Port::West, 10);
        CHECK_EQ(engine.state(), State::ForcedSwitch);
        CHECK(!engine.isPortBlocked(Port::West));

        engine.onRaps(makeRaps(Request::Nr), Port::West, 30);
        CHECK_EQ(engine.state(), State::Pending);
        const std::uint32_t flushes_before = engine.fdbFlushCount();

        const Actions complete =
            engine.onRaps(makeRaps(Request::Nr, true, true), Port::West, 55);
        CHECK_EQ(engine.state(), State::Idle);
        CHECK(engine.isPortBlocked(Port::West));
        CHECK(hasPortAction(complete, ActionKind::BlockPort, Port::West));
        CHECK_EQ(engine.fdbFlushCount(), flushes_before);
    }
    {
        Engine engine(makeConfig(RingRole::RplNeighbour, Port::West), 0);
        engine.start(0);
        engine.onRaps(makeRaps(Request::Fs), Port::West, 10);
        engine.onRaps(makeRaps(Request::Nr), Port::West, 30);
        const std::uint32_t flushes_before = engine.fdbFlushCount();

        engine.onRaps(makeRaps(Request::Nr, true, false), Port::West, 55);
        CHECK_EQ(engine.state(), State::Idle);
        CHECK(engine.fdbFlushCount() == flushes_before + 1);
    }
}

TEST_CASE(nr_rb_without_dnf_causes_flush) {
    Engine engine(makeConfig(RingRole::Normal), 0);
    engine.start(0);
    engine.onRaps(makeRaps(Request::Sf), Port::West, 10);
    engine.onRaps(makeRaps(Request::Nr), Port::West, 30);
    const std::uint32_t before = engine.fdbFlushCount();
    const Actions complete =
        engine.onRaps(makeRaps(Request::Nr, true, false), Port::West, 55);
    CHECK_EQ(engine.state(), State::Idle);
    CHECK(hasFlush(complete));
    CHECK_EQ(engine.fdbFlushCount(), before + 1);
}

TEST_CASE(periodic_idle_nr_rb_uses_dnf_and_does_not_flush) {
    Engine engine(makeConfig(RingRole::RplOwner, Port::East), 0);
    engine.start(0);
    const std::uint32_t flushes = engine.fdbFlushCount();
    const Actions periodic = engine.onTick(1000);
    CHECK_EQ(engine.state(), State::Idle);
    CHECK(hasTransmitRb(periodic, Request::Nr, true));
    for (std::size_t i = 0; i < periodic.count; ++i) {
        if (periodic[i].kind == ActionKind::Transmit &&
            periodic[i].pdu.request == Request::Nr) {
            CHECK(periodic[i].pdu.dnf);
        }
    }
    CHECK_EQ(engine.fdbFlushCount(), flushes);
}
