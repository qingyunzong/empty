#include "mplstp/psc.hpp"

#include <cstdio>
#include <deque>
#include <vector>

using namespace mplstp;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            ++g_failures;                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
        }                                                                    \
    } while (0)

#define CHECK_EQ(actual, expected)                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        auto actualVal_ = (actual);                                          \
        auto expectedVal_ = (expected);                                      \
        if (!(actualVal_ == expectedVal_)) {                                 \
            ++g_failures;                                                    \
            std::printf("FAIL %s:%d  %s == %s (got %d want %d)\n",           \
                        __FILE__, __LINE__, #actual, #expected,              \
                        static_cast<int>(actualVal_),                        \
                        static_cast<int>(expectedVal_));                     \
        }                                                                    \
    } while (0)

// ---------------------------------------------------------------------------
// Codec tests
// ---------------------------------------------------------------------------

void testCodecGoldenBytes() {
    struct Row {
        PscHeader header;
        std::uint8_t bytes[4];
    };
    auto makeHeader = [](Request request, ProtectionType pt, bool rev,
                         bool fpath, Path path, std::uint16_t tlv) {
        PscHeader h{};
        h.version = kPscVersion;
        h.request = request;
        h.protectionType = pt;
        h.revertive = rev;
        h.fPath = fpath;
        h.path = path;
        h.tlvLength = tlv;
        return h;
    };
    const Row rows[] = {
        {makeHeader(Request::NoRequest, ProtectionType::Switched1to1, true,
                    false, Path::Working, 0),
         {0x00, 0xA0, 0x00, 0x00}},
        {makeHeader(Request::SignalFailWorking, ProtectionType::Switched1to1,
                    true, false, Path::Protection, 0),
         {0x06, 0xA1, 0x00, 0x00}},
        {makeHeader(Request::Lockout, ProtectionType::Switched1to1, false,
                    true, Path::Working, 0),
         {0x09, 0x90, 0x00, 0x00}},
        {makeHeader(Request::SignalFailProtection,
                    ProtectionType::Switched1to1, true, true, Path::Working,
                    256),
         {0x08, 0xB0, 0x01, 0x00}},
        {makeHeader(Request::ForcedSwitch, ProtectionType::Switched1to1,
                    false, false, Path::Protection, 7),
         {0x07, 0x81, 0x00, 0x07}},
        {makeHeader(Request::Exercise, ProtectionType::Permanent1Plus1, true,
                    false, Path::Working, 0),
         {0x04, 0x60, 0x00, 0x00}},
    };
    for (const Row& row : rows) {
        std::uint8_t buffer[kPscHeaderSize + kMaxTlvLen] = {};
        CHECK_EQ(encodePsc(row.header, buffer, sizeof(buffer)),
                 PscStatus::Ok);
        for (int i = 0; i < 4; ++i) {
            CHECK_EQ(buffer[i], row.bytes[i]);
        }
        PscHeader decoded;
        const std::uint16_t datagramLength =
            static_cast<std::uint16_t>(kPscHeaderSize + row.header.tlvLength);
        CHECK_EQ(decodePsc(buffer, datagramLength, decoded), PscStatus::Ok);
        CHECK(decoded == row.header);
    }
}

void testCodecRejection() {
    PscHeader header{};
    std::uint8_t buffer[8] = {};

    CHECK_EQ(encodePsc(header, nullptr, sizeof(buffer)),
             PscStatus::NullBuffer);
    CHECK_EQ(encodePsc(header, buffer, 3), PscStatus::BufferTooShort);

    PscHeader badVersion = header;
    badVersion.version = 1;
    CHECK_EQ(encodePsc(badVersion, buffer, sizeof(buffer)),
             PscStatus::BadVersion);

    PscHeader unknownRequest = header;
    unknownRequest.request = static_cast<Request>(10);
    CHECK_EQ(encodePsc(unknownRequest, buffer, sizeof(buffer)),
             PscStatus::UnknownRequest);

    PscHeader badPath = header;
    badPath.path = static_cast<Path>(2);
    CHECK_EQ(encodePsc(badPath, buffer, sizeof(buffer)), PscStatus::BadPath);

    PscHeader badPt = header;
    badPt.protectionType = ProtectionType::Reserved;
    CHECK_EQ(encodePsc(badPt, buffer, sizeof(buffer)),
             PscStatus::BadProtectionType);

    PscHeader hugeTlv = header;
    hugeTlv.tlvLength = kMaxTlvLen + 1;
    CHECK_EQ(encodePsc(hugeTlv, buffer, sizeof(buffer)),
             PscStatus::TlvLenOutOfRange);

    std::uint8_t raw[4] = {0x20, 0x80, 0x00, 0x00};
    PscHeader decoded;
    CHECK_EQ(decodePsc(raw, 4, decoded), PscStatus::BadVersion);

    raw[0] = 0x0F;
    CHECK_EQ(decodePsc(raw, 4, decoded), PscStatus::UnknownRequest);

    raw[0] = 0x00;
    raw[1] = 0xC0;
    CHECK_EQ(decodePsc(raw, 4, decoded), PscStatus::BadProtectionType);

    raw[1] = 0x82;
    CHECK_EQ(decodePsc(raw, 4, decoded), PscStatus::BadPath);

    raw[1] = 0x80;
    raw[2] = 0x00;
    raw[3] = 0x10;
    CHECK_EQ(decodePsc(raw, 4, decoded), PscStatus::TlvLenOutOfRange);

    CHECK_EQ(decodePsc(nullptr, 4, decoded), PscStatus::NullBuffer);
    CHECK_EQ(decodePsc(raw, 2, decoded), PscStatus::BufferTooShort);

    std::uint8_t withTlv[8] = {0x00, 0xA0, 0x00, 0x04,
                               0xAA, 0xBB, 0xCC, 0xDD};
    CHECK_EQ(decodePsc(withTlv, 8, decoded), PscStatus::Ok);
    CHECK_EQ(decoded.tlvLength, static_cast<std::uint16_t>(4));
}

void testPriorityOrdering() {
    const Request order[] = {
        Request::NoRequest,       Request::DoNotRevert,
        Request::Exercise,        Request::WaitToRestore,
        Request::ManualSwitch,    Request::SignalFailWorking,
        Request::ForcedSwitch,    Request::SignalFailProtection,
        Request::Lockout};
    for (std::size_t i = 1; i < sizeof(order) / sizeof(order[0]); ++i) {
        CHECK(requestPriority(order[i]) > requestPriority(order[i - 1]));
    }
}

// ---------------------------------------------------------------------------
// Two-end asynchronous simulator
// ---------------------------------------------------------------------------

struct TimedPsc {
    int deliverAt;
    unsigned long sequence;
    PscHeader header;
};

class NetworkSim {
public:
    NetworkSim() {
        PscConfig revertive;
        revertive.revertive = true;
        PscConfig nonRevertive = revertive;
        nonRevertive.revertive = false;
        node_[0] = PscStateMachine(revertive);
        node_[1] = PscStateMachine(nonRevertive);
        node_[0].setWtrPeriod(kWtrPeriod);
        node_[1].setWtrPeriod(kWtrPeriod);
    }

    PscStateMachine& node(int index) { return node_[index]; }

    void resetForMode(const PscConfig& cfg0, const PscConfig& cfg1,
                      std::uint32_t wtrPeriod) {
        queue_[0].clear();
        queue_[1].clear();
        sequence_[0] = sequence_[1] = 0;
        lastSequence_[0] = lastSequence_[1] = 0;
        node_[0] = PscStateMachine(cfg0);
        node_[1] = PscStateMachine(cfg1);
        node_[0].setWtrPeriod(wtrPeriod);
        node_[1].setWtrPeriod(wtrPeriod);
    }

    void localEvent(int index, LocalEvent event) {
        node_[index].onLocalEvent(event);
        queue_[index].clear();
        forward(index);
    }

    void clearDefect(int index, LocalEvent defect) {
        node_[index].clearLocalCondition(defect);
        queue_[index].clear();
        forward(index);
    }

    bool pumpOnce() {
        bool delivered = false;
        for (int from = 0; from < 2; ++from) {
            auto& queue = queue_[from];
            while (!queue.empty() && queue.front().deliverAt <= tick_) {
                TimedPsc message = queue.front();
                queue.pop_front();
                // PSC is a periodic state snapshot: stale in-flight frames
                // describing an older state are superseded and must not
                // re-latch the receiver.
                if (message.sequence < lastSequence_[from]) {
                    continue;
                }
                lastSequence_[from] = message.sequence;
                node_[1 - from].onRemotePsc(message.header);
                forward(1 - from);
                delivered = true;
            }
        }
        ++tick_;
        return delivered;
    }

    void settle(int maxRounds = 60) {
        int idleRounds = 0;
        while (idleRounds < 5 && maxRounds-- > 0) {
            idleRounds = pumpOnce() ? 0 : idleRounds + 1;
        }
    }

    void advanceWtr(int index, std::uint32_t ms) {
        const bool runningBefore = node_[index].wtrRunning();
        node_[index].tickWtr(ms);
        if (runningBefore) {
            forward(index);
        }
    }

    void remoteTimeout(int index) {
        queue_[1 - index].clear();
        node_[index].onRemoteTimeout();
        forward(index);
    }

    // Protection-LSP unavailability (LO/SF-P) is withdrawn in real networks
    // when the stale PSC echo ages out past the hold-off interval. Model that
    // by expiring remote state at both ends and draining both directions.
    void pscHoldOffExpire() {
        queue_[0].clear();
        queue_[1].clear();
        node_[0].onRemoteTimeout();
        node_[1].onRemoteTimeout();
        forward(0);
        forward(1);
    }

    bool selectorsAgree() const {
        return node_[0].selector() == node_[1].selector();
    }

    bool statesAgree() const { return node_[0].state() == node_[1].state(); }

private:
    static constexpr std::uint32_t kWtrPeriod = 100;

    void forward(int from) {
        const PscHeader header = node_[from].output().psc;
        std::uint8_t wire[4];
        if (encodePsc(header, wire, sizeof(wire)) != PscStatus::Ok) {
            ++g_failures;
            std::printf("FAIL: node %d produced an unencodable PSC\n", from);
            return;
        }
        PscHeader recoded;
        if (decodePsc(wire, 4, recoded) != PscStatus::Ok ||
            !(recoded == header)) {
            ++g_failures;
            std::printf("FAIL: node %d PSC did not survive the wire\n", from);
            return;
        }
        const int delay = (tick_ & 0x1) ? 2 : 1;
        queue_[from].push_back(
            {tick_ + delay, ++sequence_[from], header});
    }

    int tick_ = 0;
    PscStateMachine node_[2];
    std::deque<TimedPsc> queue_[2];
    unsigned long sequence_[2] = {0, 0};
    unsigned long lastSequence_[2] = {0, 0};
};

} // namespace

void testStartupNormal() {
    NetworkSim sim;
    sim.settle();
    CHECK_EQ(sim.node(0).state(), PscState::Normal);
    CHECK_EQ(sim.node(1).state(), PscState::Normal);
    CHECK(sim.selectorsAgree());
    CHECK_EQ(sim.node(0).selector(), Path::Working);
    CHECK_EQ(sim.node(0).output().psc.request, Request::NoRequest);
    CHECK_EQ(sim.node(1).output().psc.revertive, false);
}

void testSfWorkingWithRevertiveWtr() {
    // Both ends are revertive; the non-revertive path is covered by
    // testNonRevertiveSwitching. Build a revertive-only pair explicitly.
    PscConfig revertive;
    revertive.revertive = true;
    NetworkSim sim;
    sim.resetForMode(revertive, revertive, 100);
    sim.localEvent(0, LocalEvent::SignalFailWorking);
    sim.settle();

    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(sim.node(i).state(), PscState::ProtectingFailure);
        CHECK_EQ(sim.node(i).selector(), Path::Protection);
        CHECK_EQ(sim.node(i).output().psc.request,
                 Request::SignalFailWorking);
    }

    // Defect clears: revertive node enters WTR, non-revertive node parks DNR;
    // both keep traffic on protection so no black hole occurs.
    sim.clearDefect(0, LocalEvent::SignalFailWorking);
    sim.settle();
    CHECK_EQ(sim.node(0).state(), PscState::WaitToRestore);
    CHECK_EQ(sim.node(1).state(), PscState::WaitToRestore);
    CHECK(sim.node(0).wtrRunning());
    CHECK_EQ(sim.node(0).selector(), Path::Protection);
    CHECK_EQ(sim.node(1).selector(), Path::Protection);

    // A fresh SF-W during WTR preempts the wait immediately.
    sim.localEvent(0, LocalEvent::SignalFailWorking);
    sim.settle();
    CHECK(!sim.node(0).wtrRunning());
    CHECK_EQ(sim.node(0).state(), PscState::ProtectingFailure);
    CHECK_EQ(sim.node(1).state(), PscState::ProtectingFailure);

    // Clear again and let WTR expire: revertive node returns to working.
    sim.clearDefect(0, LocalEvent::SignalFailWorking);
    sim.settle();
    CHECK_EQ(sim.node(0).state(), PscState::WaitToRestore);
    sim.advanceWtr(0, 100);
    sim.settle();
    CHECK_EQ(sim.node(0).state(), PscState::Normal);
    CHECK_EQ(sim.node(0).selector(), Path::Working);
    CHECK_EQ(sim.node(1).state(), PscState::Normal);
    CHECK(sim.selectorsAgree());
    CHECK_EQ(sim.node(1).selector(), Path::Working);
}

void testFaultPreemption() {
    NetworkSim sim;

    // MS moves both ends to protection.
    sim.localEvent(0, LocalEvent::ManualSwitch);
    sim.settle();
    CHECK_EQ(sim.node(0).state(), PscState::ProtectingAdministrative);
    CHECK_EQ(sim.node(1).state(), PscState::ProtectingAdministrative);

    // FS > MS, raised asynchronously at the opposite end.
    sim.localEvent(1, LocalEvent::ForcedSwitch);
    sim.settle();
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(sim.node(i).state(), PscState::ProtectingAdministrative);
        CHECK_EQ(sim.node(i).output().psc.request, Request::ForcedSwitch);
        CHECK_EQ(sim.node(i).selector(), Path::Protection);
    }

    // SF-P > FS: protection LSP failure forces traffic back to working.
    sim.localEvent(0, LocalEvent::SignalFailProtection);
    sim.settle();
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(sim.node(i).state(), PscState::Unavailable);
        CHECK_EQ(sim.node(i).selector(), Path::Working);
        CHECK_EQ(sim.node(i).output().psc.request,
                 Request::SignalFailProtection);
        CHECK_EQ(sim.node(i).output().psc.fPath, true);
    }

    // A genuine remote LO > SF-P: lockout raised independently at the far
    // end wins arbitration while traffic stays on the working selector.
    sim.localEvent(1, LocalEvent::Lockout);
    sim.settle();
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(sim.node(i).state(), PscState::Unavailable);
        CHECK_EQ(sim.node(i).output().psc.request, Request::Lockout);
        CHECK_EQ(sim.node(i).selector(), Path::Working);
    }

    // Withdraw the remote LO first: the still-latched local SF-P resurfaces.
    sim.clearDefect(1, LocalEvent::Lockout);
    sim.pscHoldOffExpire();
    sim.settle();
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(sim.node(i).output().psc.request,
                 Request::SignalFailProtection);
    }

    // Clear SF-P: FS (still active at node 1) takes over again.
    sim.clearDefect(0, LocalEvent::SignalFailProtection);
    sim.pscHoldOffExpire();
    sim.settle();
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(sim.node(i).state(), PscState::ProtectingAdministrative);
        CHECK_EQ(sim.node(i).output().psc.request, Request::ForcedSwitch);
    }

    // Clear FS: the original MS resurfaces once the stale FS echo ages out.
    sim.localEvent(1, LocalEvent::Clear);
    sim.pscHoldOffExpire();
    sim.settle();
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(sim.node(i).state(), PscState::ProtectingAdministrative);
        CHECK_EQ(sim.node(i).output().psc.request, Request::ManualSwitch);
    }

    // Final Clear returns both ends to Normal on the working selector.
    sim.localEvent(0, LocalEvent::Clear);
    sim.pscHoldOffExpire();
    sim.settle();
    CHECK_EQ(sim.node(0).state(), PscState::Normal);
    CHECK_EQ(sim.node(1).state(), PscState::Normal);
    CHECK(sim.selectorsAgree());
    CHECK_EQ(sim.node(0).selector(), Path::Working);
}


void testNonRevertiveSwitching() {
    PscConfig config;
    config.revertive = false;
    PscStateMachine nodeA(config);
    PscStateMachine nodeB(config);
    nodeA.setWtrPeriod(100);
    nodeB.setWtrPeriod(100);

    auto exchange = [&]() {
        for (int round = 0; round < 10; ++round) {
            PscHeader fromA = nodeA.output().psc;
            PscHeader fromB = nodeB.output().psc;
            nodeB.onRemotePsc(fromA);
            nodeA.onRemotePsc(fromB);
        }
    };

    nodeA.onLocalEvent(LocalEvent::SignalFailWorking);
    exchange();
    exchange();
    CHECK_EQ(nodeA.state(), PscState::ProtectingFailure);
    CHECK_EQ(nodeB.state(), PscState::ProtectingFailure);
    CHECK_EQ(nodeA.output().psc.revertive, false);

    nodeA.clearLocalCondition(LocalEvent::SignalFailWorking);
    exchange();
    exchange();
    CHECK_EQ(nodeA.state(), PscState::DoNotRevert);
    CHECK_EQ(nodeB.state(), PscState::DoNotRevert);
    CHECK_EQ(nodeA.selector(), Path::Protection);
    CHECK(!nodeA.wtrRunning());

    // Timer ticks never move a non-revertive node out of DNR.
    CHECK(!nodeA.tickWtr(1000));
    CHECK_EQ(nodeA.state(), PscState::DoNotRevert);

    // A Clear makes the clearing end send NR; the peer, which only mirrored
    // that protection engagement, converges back as well so the selectors
    // never disagree (no black hole).
    nodeA.onLocalEvent(LocalEvent::Clear);
    exchange();
    CHECK_EQ(nodeA.state(), PscState::Normal);
    CHECK_EQ(nodeB.state(), PscState::Normal);

    // The peer operator's Clear then keeps both ends stably on working.
    nodeB.onLocalEvent(LocalEvent::Clear);
    exchange();
    exchange();
    CHECK_EQ(nodeA.state(), PscState::Normal);
    CHECK_EQ(nodeB.state(), PscState::Normal);
    CHECK(nodeA.selector() == nodeB.selector());
    CHECK_EQ(nodeB.selector(), Path::Working);
}

void testExerciseNeverSwitches() {
    NetworkSim sim;
    sim.localEvent(0, LocalEvent::Exercise);
    sim.settle();
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(sim.node(i).selector(), Path::Working);
        CHECK_EQ(sim.node(i).output().psc.request, Request::Exercise);
        CHECK_EQ(sim.node(i).state(), PscState::Normal);
    }
    sim.localEvent(0, LocalEvent::Clear);
    sim.settle();
    CHECK_EQ(sim.node(0).state(), PscState::Normal);
    CHECK_EQ(sim.node(1).state(), PscState::Normal);
}

void testRemoteTimeoutFallsBackToNr() {
    NetworkSim sim;
    sim.localEvent(0, LocalEvent::ManualSwitch);
    sim.settle();
    CHECK_EQ(sim.node(1).state(), PscState::ProtectingAdministrative);

    // The command is withdrawn and the response PSC is lost in transit: the
    // receiving end treats message loss as NR from the peer.
    sim.localEvent(0, LocalEvent::Clear);
    sim.remoteTimeout(1);
    sim.settle();
    CHECK_EQ(sim.node(1).state(), PscState::Normal);
    CHECK_EQ(sim.node(0).state(), PscState::Normal);
    CHECK_EQ(sim.node(1).state(), PscState::Normal);
    CHECK(sim.selectorsAgree());
}

void testEqualPriorityFPathArbitration() {
    PscConfig config;
    PscStateMachine node(config);

    // Symmetric LO requests: identical priority and identical FPath bits,
    // the local end is chosen deterministically (no oscillation).
    node.onLocalEvent(LocalEvent::Lockout);
    node.onRemotePsc(node.output().psc);
    CHECK_EQ(node.state(), PscState::Unavailable);
    CHECK_EQ(node.output().psc.request, Request::Lockout);
    CHECK_EQ(node.output().psc.fPath, true);

    // Remote SF-P cannot preempt local LO because LO outranks SF-P.
    PscHeader sfp = node.output().psc;
    sfp.request = Request::SignalFailProtection;
    node.onRemotePsc(sfp);
    CHECK_EQ(node.output().psc.request, Request::Lockout);

    // SF-P always sets FPath on both ends, so equal-priority SF-P arbitration
    // is symmetric and must remain stable instead of oscillating.
    PscStateMachine other(config);
    other.onLocalEvent(LocalEvent::SignalFailProtection);
    other.onRemotePsc(other.output().psc);
    CHECK_EQ(other.state(), PscState::Unavailable);
    CHECK_EQ(other.output().psc.request, Request::SignalFailProtection);
    CHECK_EQ(other.output().psc.fPath, true);
    CHECK_EQ(other.selector(), Path::Working);
}

void testWtrExpiryEvent() {
    PscConfig config;
    PscStateMachine node(config);
    PscStateMachine peer(config);
    node.setWtrPeriod(1000);
    peer.setWtrPeriod(1000);

    auto exchange = [&]() {
        for (int round = 0; round < 10; ++round) {
            PscHeader fromNode = node.output().psc;
            PscHeader fromPeer = peer.output().psc;
            peer.onRemotePsc(fromNode);
            node.onRemotePsc(fromPeer);
        }
    };

    node.onLocalEvent(LocalEvent::SignalFailWorking);
    exchange();
    exchange();
    CHECK_EQ(node.state(), PscState::ProtectingFailure);

    node.clearLocalCondition(LocalEvent::SignalFailWorking);
    exchange();
    exchange();
    CHECK_EQ(node.state(), PscState::WaitToRestore);
    CHECK(node.wtrRunning());

    // Explicit WTR-Expires event is equivalent to timer exhaustion.
    node.onLocalEvent(LocalEvent::WtrExpires);
    exchange();
    exchange();
    CHECK(!node.wtrRunning());
    CHECK_EQ(node.state(), PscState::Normal);
    CHECK_EQ(node.selector(), Path::Working);
}

void testLockoutEchoSuppression() {
    // A single-end LO, once withdrawn, must not be kept alive by the peer's
    // echoed LO frame: both ends have to return to Normal without needing an
    // external PSC timeout (no protection-state deadlock).
    PscConfig config;
    PscStateMachine nodeA(config);
    PscStateMachine nodeB(config);

    auto exchange = [&]() {
        for (int round = 0; round < 10; ++round) {
            PscHeader fromA = nodeA.output().psc;
            PscHeader fromB = nodeB.output().psc;
            nodeB.onRemotePsc(fromA);
            nodeA.onRemotePsc(fromB);
        }
    };

    nodeA.onLocalEvent(LocalEvent::Lockout);
    exchange();
    CHECK_EQ(nodeA.state(), PscState::Unavailable);
    CHECK_EQ(nodeB.state(), PscState::Unavailable);
    CHECK_EQ(nodeB.output().psc.request, Request::Lockout);

    nodeA.clearLocalCondition(LocalEvent::Lockout);
    exchange();
    CHECK_EQ(nodeA.state(), PscState::Normal);
    CHECK_EQ(nodeB.state(), PscState::Normal);
    CHECK_EQ(nodeA.output().psc.request, Request::NoRequest);
    CHECK_EQ(nodeB.output().psc.request, Request::NoRequest);
    CHECK(nodeA.selector() == nodeB.selector());
}

void testWtrReFaultStaysOnProtection() {
    // Re-entrant SF-W during WTR must preempt the timer and never drop traffic
    // onto the still-faulty working LSP.
    PscConfig config;
    PscStateMachine node(config);
    node.setWtrPeriod(1000);

    node.onLocalEvent(LocalEvent::SignalFailWorking);
    CHECK_EQ(node.state(), PscState::ProtectingFailure);
    node.clearLocalCondition(LocalEvent::SignalFailWorking);
    CHECK_EQ(node.state(), PscState::WaitToRestore);
    CHECK(node.wtrRunning());
    CHECK_EQ(node.selector(), Path::Protection);

    // Partial WTR countdown followed by a fresh failure.
    node.tickWtr(400);
    CHECK(node.wtrRunning());
    node.onLocalEvent(LocalEvent::SignalFailWorking);
    CHECK(!node.wtrRunning());
    CHECK_EQ(node.state(), PscState::ProtectingFailure);
    CHECK_EQ(node.selector(), Path::Protection);

    // Clear again: a brand new WTR starts from the full period.
    node.clearLocalCondition(LocalEvent::SignalFailWorking);
    CHECK_EQ(node.state(), PscState::WaitToRestore);
    CHECK_EQ(node.wtrRemaining(), 1000u);
}

int main() {
    testCodecGoldenBytes();
    testCodecRejection();
    testPriorityOrdering();
    testStartupNormal();
    testSfWorkingWithRevertiveWtr();
    testFaultPreemption();
    testNonRevertiveSwitching();
    testExerciseNeverSwitches();
    testRemoteTimeoutFallsBackToNr();
    testEqualPriorityFPathArbitration();
    testWtrExpiryEvent();
    testLockoutEchoSuppression();
    testWtrReFaultStaysOnProtection();

    if (g_failures == 0) {
        std::printf("all tests: %d checks passed\n", g_checks);
        return 0;
    }
    std::printf("%d/%d checks failed\n", g_failures, g_checks);
    return 1;
}
