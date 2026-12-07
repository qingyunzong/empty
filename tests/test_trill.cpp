#include <algorithm>
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <set>
#include <vector>

#include "trill/distribution_tree.hpp"
#include "trill/header.hpp"
#include "trill/nickname_allocator.hpp"
#include "trill/rbridge.hpp"

using namespace trill;

namespace {

int g_checks = 0;

void check(bool condition, const char* message) {
    ++g_checks;
    if (!condition) {
        std::fprintf(stderr, "CHECK FAILED: %s\n", message);
        std::abort();
    }
}

SystemId makeSystemId(std::initializer_list<std::uint8_t> bytes) {
    assert(bytes.size() == 6);
    SystemId id{};
    std::size_t index = 0;
    for (std::uint8_t byte : bytes) {
        id[index++] = byte;
    }
    return id;
}

TrillHeader sampleHeader(bool multicast, Nickname egress, Nickname ingress,
                         std::uint8_t hopCount = 10) {
    TrillHeader header;
    header.multicast = multicast;
    header.egressNickname = egress;
    header.ingressNickname = ingress;
    header.hopCount = hopCount;
    return header;
}

void testHeaderEncodeDecode() {
    TrillHeader header = sampleHeader(true, 0x1234, 0xABCD, 0x2A);
    header.opLength = 2;

    std::vector<std::uint8_t> encoded = encodeHeader(header);
    check(encoded.size() == kTrillHeaderSize, "header is six bytes");
    check(encoded[0] == 0x22, "version/m/op-length byte");
    check(encoded[1] == 0x2A, "hop count byte");
    check(encoded[2] == 0x12 && encoded[3] == 0x34, "egress nickname");
    check(encoded[4] == 0xAB && encoded[5] == 0xCD, "ingress nickname");

    TrillHeader decoded;
    check(decodeHeader(encoded, decoded) == HeaderError::kNone,
          "decode succeeds");
    check(decoded.version == 0, "version zero");
    check(decoded.multicast, "M bit preserved");
    check(decoded.opLength == 2, "op-length preserved");
    check(decoded.hopCount == 0x2A, "hop count preserved");
    check(decoded.egressNickname == 0x1234, "egress preserved");
    check(decoded.ingressNickname == 0xABCD, "ingress preserved");

    std::vector<std::uint8_t> unicast =
        encodeHeader(sampleHeader(false, 0x0100, 0x0200, 5));
    check((unicast[0] & 0x20) == 0, "unicast M bit clear");
}

void testHeaderValidation() {
    TrillHeader badVersion = sampleHeader(false, 100, 200);
    badVersion.version = 1;
    check(encodeHeader(badVersion).empty(), "bad version rejected");

    TrillHeader badHops = sampleHeader(false, 100, 200);
    badHops.hopCount = 0;
    check(encodeHeader(badHops).empty(), "zero hop count rejected on encode");
    badHops.hopCount = 64;
    check(encodeHeader(badHops).empty(), "oversized hop count rejected");

    TrillHeader reservedEgress = sampleHeader(false, 0x0000, 200);
    check(encodeHeader(reservedEgress).empty(),
          "nickname zero rejected as egress");
    reservedEgress.egressNickname = 0xFFC0;
    check(encodeHeader(reservedEgress).empty(),
          "0xFFC0 rejected as egress");
    reservedEgress.egressNickname = 0xFFFF;
    check(encodeHeader(reservedEgress).empty(),
          "0xFFFF rejected as egress");

    TrillHeader reservedIngress = sampleHeader(false, 100, 0xFFF0);
    check(encodeHeader(reservedIngress).empty(),
          "reserved range rejected as ingress");

    std::uint8_t small[3] = {0, 0, 0};
    TrillHeader ignored;
    check(decodeHeader(small, sizeof(small), ignored) ==
              HeaderError::kBufferTooSmall,
          "short buffer rejected");

    std::vector<std::uint8_t> wire =
        encodeHeader(sampleHeader(false, 100, 200, 1));
    wire[0] = static_cast<std::uint8_t>(0x40 | (wire[0] & 0x1F));
    check(decodeHeader(wire, ignored) == HeaderError::kBadVersion,
          "bad version rejected on decode");

    wire = encodeHeader(sampleHeader(false, 100, 200, 1));
    wire[1] = 0;
    check(decodeHeader(wire, ignored) == HeaderError::kHopCountZero,
          "zero wire hop count rejected");

    wire = encodeHeader(sampleHeader(false, 100, 200, 1));
    wire[2] = 0xFF;
    wire[3] = 0xFE;
    check(decodeHeader(wire, ignored) ==
              HeaderError::kReservedEgressNickname,
          "reserved egress rejected on decode");
}

void testHopCountDecrement() {
    std::vector<std::uint8_t> frame =
        encodeHeader(sampleHeader(false, 100, 200, 3));
    check(decrementHopCount(frame.data(), frame.size()) == HeaderError::kNone,
          "hop 3 -> 2 forwards");
    check((frame[1] & 0x3F) == 2, "hop count now two");
    check(decrementHopCount(frame.data(), frame.size()) == HeaderError::kNone,
          "hop 2 -> 1 forwards");
    check(decrementHopCount(frame.data(), frame.size()) ==
              HeaderError::kHopCountZero,
          "hop 1 -> 0 drops");
    check((frame[1] & 0x3F) == 0, "hop count now zero");
}

void testNicknamePriorityArbitration() {
    NicknameAllocator allocator(0x100, 0x200);
    SystemId rb1 = makeSystemId({0x01, 0, 0, 0, 0, 0x01});
    SystemId rb2 = makeSystemId({0x01, 0, 0, 0, 0, 0x02});

    check(allocator.submitClaim({rb1, 0x150, 50}) == AllocationError::kNone,
          "claim one accepted");
    check(allocator.submitClaim({rb2, 0x150, 80}) == AllocationError::kNone,
          "claim two accepted");

    AllocationResult result = allocator.resolve();
    check(result.error == AllocationError::kNone, "resolution succeeds");
    check(result.assignments.size() == 2, "two assignments");
    check(allocator.assignedNickname(rb2) == 0x150,
          "higher priority keeps nickname");
    check(allocator.assignedNickname(rb1) == 0x100,
          "lower priority relocates to lowest free nickname");

    auto rb1Assignment =
        std::find_if(result.assignments.begin(), result.assignments.end(),
                     [&](const NicknameAssignment& item) {
                         return compareSystemId(item.systemId, rb1) == 0;
                     });
    check(rb1Assignment->relocated, "relocation flagged");
    check(rb1Assignment->originalNickname == 0x150,
          "original nickname recorded");
}

void testNicknameSystemIdTieBreak() {
    NicknameAllocator allocator(0x100, 0x200);
    SystemId smaller = makeSystemId({0x00, 0, 0, 0, 0, 0x10});
    SystemId larger = makeSystemId({0x00, 0, 0, 0, 0, 0x20});

    allocator.submitClaim({smaller, 0x150, 50});
    allocator.submitClaim({larger, 0x150, 50});
    allocator.resolve();

    check(allocator.assignedNickname(larger) == 0x150,
          "larger system id wins priority tie");
    check(allocator.assignedNickname(smaller) == 0x100,
          "smaller system id relocates");
}

void testNicknameDeterministicRelocation() {
    NicknameAllocator allocator(0x100, 0x104);
    SystemId a = makeSystemId({0, 0, 0, 0, 0, 1});
    SystemId b = makeSystemId({0, 0, 0, 0, 0, 2});
    SystemId c = makeSystemId({0, 0, 0, 0, 0, 3});

    allocator.submitClaim({a, 0x102, 10});
    allocator.submitClaim({b, 0x102, 20});
    allocator.submitClaim({c, 0x103, 30});
    AllocationResult result = allocator.resolve();

    check(allocator.assignedNickname(b) == 0x102, "b keeps claimed nickname");
    check(allocator.assignedNickname(c) == 0x103, "c keeps claimed nickname");
    check(allocator.assignedNickname(a) == 0x100,
          "a takes lowest free nickname 0x100");

    AllocationResult repeat = allocator.resolve();
    check(repeat.assignments.size() == result.assignments.size(),
          "stable assignment count");
    check(allocator.assignedNickname(a) == 0x100, "stable relocation");

    check(allocator.hasConflict(0x102), "conflict detected");
    check(!allocator.hasConflict(0x103), "no conflict on unique nickname");
}

void testNicknamePoolExhaustion() {
    NicknameAllocator allocator(0x100, 0x101);
    SystemId a = makeSystemId({0, 0, 0, 0, 0, 1});
    SystemId b = makeSystemId({0, 0, 0, 0, 0, 2});
    SystemId c = makeSystemId({0, 0, 0, 0, 0, 3});

    allocator.submitClaim({a, 0x100, 10});
    allocator.submitClaim({b, 0x100, 20});
    allocator.submitClaim({c, 0x100, 30});
    AllocationResult result = allocator.resolve();
    check(result.error == AllocationError::kPoolExhausted,
          "pool exhaustion reported");
}

void testReservedClaimRejected() {
    NicknameAllocator allocator;
    SystemId rb = makeSystemId({0, 0, 0, 0, 0, 9});
    check(allocator.submitClaim({rb, 0x0000, 10}) ==
              AllocationError::kReservedNickname,
          "zero nickname claim rejected");
    check(allocator.submitClaim({rb, 0xFFFF, 10}) ==
              AllocationError::kReservedNickname,
          "0xFFFF claim rejected");
}

void testMultiGroupConflictRelocation() {
    NicknameAllocator allocator(0x100, 0x110);
    SystemId s1 = makeSystemId({0, 0, 0, 0, 0, 1});
    SystemId s2 = makeSystemId({0, 0, 0, 0, 0, 2});
    SystemId s3 = makeSystemId({0, 0, 0, 0, 0, 3});
    SystemId s4 = makeSystemId({0, 0, 0, 0, 0, 4});
    SystemId s5 = makeSystemId({0, 0, 0, 0, 0, 5});

    // Two conflict groups plus one unique claim.
    allocator.submitClaim({s1, 0x105, 10});
    allocator.submitClaim({s2, 0x105, 20});  // Wins 0x105.
    allocator.submitClaim({s3, 0x106, 10});
    allocator.submitClaim({s4, 0x106, 20});  // Wins 0x106.
    allocator.submitClaim({s5, 0x107, 30});  // Unique, keeps 0x107.

    AllocationResult result = allocator.resolve();
    check(result.error == AllocationError::kNone, "all claims allocated");
    check(allocator.assignedNickname(s2) == 0x105, "group one winner");
    check(allocator.assignedNickname(s4) == 0x106, "group two winner");
    check(allocator.assignedNickname(s5) == 0x107, "unique claim untouched");

    // Losers, sorted by system ID, take the lowest two free nicknames.
    check(allocator.assignedNickname(s1) == 0x100, "s1 lowest free nickname");
    check(allocator.assignedNickname(s3) == 0x101, "s3 next free nickname");

    // Every assigned nickname is unique and none is reserved.
    std::set<Nickname> unique;
    for (const NicknameAssignment& assignment : result.assignments) {
        check(!isReservedNickname(assignment.assignedNickname),
              "assigned nickname is not reserved");
        unique.insert(assignment.assignedNickname);
    }
    check(unique.size() == result.assignments.size(),
          "all assigned nicknames are unique");
}

void testRpfCheck() {
    DistributionTreeEngine engine;
    const Nickname root = 0x300;
    const Nickname ingress = 0x200;
    const PortId upstream = 10;
    const PortId rogue = 11;

    engine.addTree(root);
    engine.setRpfPort(root, ingress, upstream);

    MulticastDecision valid =
        engine.processMulticast(root, ingress, upstream, 100);
    check(valid.accepted, "valid RPF port accepted");

    MulticastDecision invalid =
        engine.processMulticast(root, ingress, rogue, 100);
    check(!invalid.accepted, "rogue ingress port dropped");
    check(invalid.dropReason == MulticastDropReason::kRpfFailed,
          "RPF failure reason");

    MulticastDecision unknown =
        engine.processMulticast(0x301, ingress, upstream, 100);
    check(!unknown.accepted &&
              unknown.dropReason == MulticastDropReason::kUnknownTree,
          "unknown tree dropped");
}

void testVlanPruning() {
    DistributionTreeEngine engine;
    const Nickname root = 0x300;
    const Nickname ingress = 0x200;
    const PortId upstream = 10;
    const PortId branchA = 20;
    const PortId branchB = 21;
    const PortId branchC = 22;

    engine.addTree(root);
    engine.setRpfPort(root, ingress, upstream);
    engine.addVlanInterest(root, branchA, 100);
    engine.addVlanInterest(root, branchB, 200);
    engine.addVlanInterest(root, branchC, 100);

    engine.setAppointedForwarder(branchA, 100, true);
    engine.setAppointedForwarder(branchB, 200, true);
    engine.setAppointedForwarder(branchC, 100, true);

    MulticastDecision vlan100 =
        engine.processMulticast(root, ingress, upstream, 100);
    check(vlan100.egressPorts.size() == 2, "two branches subscribe VLAN 100");
    check(vlan100.egressPorts[0] == branchA, "branch A ordered first");
    check(vlan100.egressPorts[1] == branchC, "branch C ordered second");

    MulticastDecision vlan200 =
        engine.processMulticast(root, ingress, upstream, 200);
    check(vlan200.egressPorts.size() == 1 &&
              vlan200.egressPorts[0] == branchB,
          "only branch B subscribes VLAN 200");

    engine.removeVlanInterest(root, branchA, 100);
    MulticastDecision pruned =
        engine.processMulticast(root, ingress, upstream, 100);
    check(pruned.egressPorts.size() == 1 &&
              pruned.egressPorts[0] == branchC,
          "branch A pruned after interest removal");
}

void testAppointedForwarderGating() {
    DistributionTreeEngine engine;
    const Nickname root = 0x300;
    const Nickname ingress = 0x200;
    const PortId upstream = 10;
    const PortId sharedA = 30;
    const PortId sharedB = 31;

    engine.addTree(root);
    engine.setRpfPort(root, ingress, upstream);
    engine.addVlanInterest(root, sharedA, 400);
    engine.addVlanInterest(root, sharedB, 400);

    // Initially only sharedA is the appointed forwarder for VLAN 400.
    engine.setAppointedForwarder(sharedA, 400, true);

    check(engine.allowLocalIngress(sharedA, 400),
          "AF port may inject local frames");
    check(!engine.allowLocalIngress(sharedB, 400),
          "non-AF port cannot inject local frames");

    MulticastDecision before =
        engine.processMulticast(root, ingress, upstream, 400);
    check(before.egressPorts.size() == 1 &&
              before.egressPorts[0] == sharedA,
          "only AF branch decapsulates BUM traffic");

    // AF failover: sharedA relinquishes, sharedB takes over the VLAN.
    engine.setAppointedForwarder(sharedA, 400, false);
    engine.setAppointedForwarder(sharedB, 400, true);

    check(!engine.allowLocalIngress(sharedA, 400),
          "old AF blocked after failover");
    check(engine.allowLocalIngress(sharedB, 400),
          "new AF injects after failover");

    MulticastDecision after =
        engine.processMulticast(root, ingress, upstream, 400);
    check(after.egressPorts.size() == 1 && after.egressPorts[0] == sharedB,
          "BUM traffic follows the new AF without duplicate branches");
}

void testRBridgeIntegration() {
    const Nickname local = 0x400;
    const Nickname root = 0x300;
    const Nickname ingress = 0x200;
    const PortId upstream = 10;
    const PortId branch = 20;

    RBridge device(local);
    device.multicastEngine().addTree(root);
    device.multicastEngine().setRpfPort(root, ingress, upstream);
    device.multicastEngine().addVlanInterest(root, branch, 500);
    device.multicastEngine().setAppointedForwarder(branch, 500, true);

    std::vector<std::uint8_t> frame =
        encodeHeader(sampleHeader(true, root, ingress, 2));
    TransitResult valid = device.receive(frame, upstream, 500);
    check(valid.status == TransitStatus::kForward, "valid multicast forwards");
    check(valid.egressPorts.size() == 1 && valid.egressPorts[0] == branch,
          "multicast replicated to interested AF branch");
    check((frame[1] & 0x3F) == 1, "frame hop count decremented in place");

    TransitResult expired = device.receive(frame, upstream, 500);
    check(expired.status == TransitStatus::kDrop &&
              expired.headerError == HeaderError::kHopCountZero,
          "frame at hop count zero is dropped");

    std::vector<std::uint8_t> rogue =
        encodeHeader(sampleHeader(true, root, ingress, 5));
    TransitResult rpfDrop = device.receive(rogue, 99, 500);
    check(rpfDrop.status == TransitStatus::kDrop &&
              rpfDrop.dropReason == MulticastDropReason::kRpfFailed,
          "RPF violation dropped at the RBridge facade");

    std::vector<std::uint8_t> unicast =
        encodeHeader(sampleHeader(false, local, ingress, 3));
    TransitResult unicastResult = device.receive(unicast, upstream, 500);
    check(unicastResult.status == TransitStatus::kForward,
          "unicast frame forwards after hop decrement");

    // Local encapsulation is gated by the AF role as well.
    TrillHeader localHeader = sampleHeader(true, root, local, 5);
    std::vector<std::uint8_t> injected =
        device.encapsulate(localHeader, nullptr, 0, branch, 500);
    check(injected.size() == kTrillHeaderSize, "AF encapsulation succeeds");
    std::vector<std::uint8_t> blocked =
        device.encapsulate(localHeader, nullptr, 0, 99, 500);
    check(blocked.empty(), "non-AF encapsulation refused");
}

}  // namespace

int main() {
    testHeaderEncodeDecode();
    testHeaderValidation();
    testHopCountDecrement();
    testNicknamePriorityArbitration();
    testNicknameSystemIdTieBreak();
    testNicknameDeterministicRelocation();
    testNicknamePoolExhaustion();
    testReservedClaimRejected();
    testMultiGroupConflictRelocation();
    testRpfCheck();
    testVlanPruning();
    testAppointedForwarderGating();
    testRBridgeIntegration();
    std::printf("all %d checks passed\n", g_checks);
    return 0;
}
