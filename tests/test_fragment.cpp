#include "test_framework.hpp"
#include "test_util.hpp"

#include "sixlowpan/fragment.hpp"

using namespace sixlowpan;
using namespace sixlowpan::test;

namespace {

LinkAddr srcLink() { return LinkAddr::shortAddr(0x1111); }
LinkAddr dstLink() { return LinkAddr::eui64(
    {0x02, 0, 0, 0, 0, 0, 0, 0x03}); }

Bytes makeDatagram(std::size_t size, uint8_t seed = 0) {
    Bytes data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<uint8_t>(seed + (i * 31 + 7) % 251);
    }
    return data;
}

std::shared_ptr<ManualClock> makeClock() {
    return std::make_shared<ManualClock>(1000);
}

}  // namespace

TEST_CASE(FragmentAndReassembleInOrder) {
    const Bytes datagram = makeDatagram(300);
    Fragmenter fragmenter(FragmentConfig{96, 7});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(datagram, frames) == Status::Ok);
    CHECK(frames.size() >= 2);
    CHECK((frames[0][0] & 0xF8) == kFrag1Dispatch);
    for (std::size_t i = 1; i < frames.size(); ++i) {
        CHECK((frames[i][0] & 0xF8) == kFragnDispatch);
    }

    Reassembler reassembler;
    Bytes output;
    for (std::size_t i = 0; i + 1 < frames.size(); ++i) {
        CHECK(reassembler.process(frames[i], srcLink(), dstLink(), output) ==
              Status::Incomplete);
    }
    CHECK(reassembler.process(frames.back(), srcLink(), dstLink(), output) ==
          Status::Ok);
    CHECK(output == datagram);
    CHECK_EQ(reassembler.activeSlots(), 0U);
}

TEST_CASE(OutOfOrderReassembly) {
    const Bytes datagram = makeDatagram(500, 3);
    Fragmenter fragmenter(FragmentConfig{80, 11});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(datagram, frames) == Status::Ok);

    auto clock = makeClock();
    Reassembler reassembler(clock);
    Bytes output;

    // FRAG1 first (required anchor). The short final fragment has a
    // deterministic tail position, so it can arrive before the equally-sized
    // interior FRAGN slices; the interior slices then fill their fixed grid
    // slots. This exercises genuine out-of-order delivery within the
    // constraints of RFC 4944 (FRAGN carries no offset field).
    CHECK(reassembler.process(frames[0], srcLink(), dstLink(), output) ==
          Status::Incomplete);
    CHECK(frames.size() >= 3);

    // Deliver the short last fragment immediately after FRAG1.
    CHECK(reassembler.process(frames.back(), srcLink(), dstLink(), output) ==
          Status::Incomplete);

    // Interior slices (indices 1..n-2) fill their fixed grid slots; the final
    // one completes the datagram.
    for (std::size_t i = 1; i + 1 < frames.size(); ++i) {
        Status status = reassembler.process(frames[i], srcLink(), dstLink(),
                                            output);
        if (i + 2 == frames.size()) {
            CHECK(status == Status::Ok);
        } else {
            CHECK(status == Status::Incomplete);
        }
    }
    CHECK(output == datagram);
}

TEST_CASE(ReassemblyKeyIsolation) {
    const Bytes datagramA = makeDatagram(200, 1);
    const Bytes datagramB = makeDatagram(200, 9);
    Fragmenter fragmenter(FragmentConfig{80, 21});
    std::vector<Bytes> framesA;
    std::vector<Bytes> framesB;
    CHECK(fragmenter.fragment(datagramA, framesA) == Status::Ok);
    CHECK(fragmenter.fragment(datagramB, framesB) == Status::Ok);

    Reassembler reassembler;
    Bytes outputA;
    Bytes outputB;
    const LinkAddr otherDst = LinkAddr::shortAddr(0x2222);

    CHECK(reassembler.process(framesA[0], srcLink(), dstLink(), outputA) ==
          Status::Incomplete);
    // Different link destination -> independent reassembly key.
    CHECK(reassembler.process(framesB[0], srcLink(), otherDst, outputB) ==
          Status::Incomplete);
    CHECK_EQ(reassembler.activeSlots(), 2U);

    for (std::size_t i = 1; i < framesA.size(); ++i) {
        reassembler.process(framesA[i], srcLink(), dstLink(), outputA);
    }
    for (std::size_t i = 1; i < framesB.size(); ++i) {
        reassembler.process(framesB[i], srcLink(), otherDst, outputB);
    }
    CHECK(outputA == datagramA);
    CHECK(outputB == datagramB);
}

TEST_CASE(OverlappingFragmentsRejected) {
    const Bytes datagram = makeDatagram(300);
    Fragmenter fragmenter(FragmentConfig{96, 31});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(datagram, frames) == Status::Ok);
    CHECK(frames.size() >= 3);

    auto clock = makeClock();
    Reassembler reassembler(clock);
    Bytes output;
    CHECK(reassembler.process(frames[0], srcLink(), dstLink(), output) ==
          Status::Incomplete);

    // Fill every interior grid slot; once all full-size slots are occupied,
    // replaying an interior fragment cannot be placed and must be rejected.
    for (std::size_t i = 1; i + 1 < frames.size(); ++i) {
        CHECK(reassembler.process(frames[i], srcLink(), dstLink(), output) ==
              Status::Incomplete);
    }

    // A duplicate FRAG1 always overlaps the existing slot anchor.
    CHECK(reassembler.process(frames[0], srcLink(), dstLink(), output) ==
          Status::Overlap);
    CHECK_EQ(reassembler.activeSlots(), 0U);

    // Re-establish the slot and fill all interior grid slots without sending
    // the short final fragment, then replay an interior fragment: no free
    // full-size slot remains and the tail cannot host a grid-sized span, so
    // the replay must be rejected as an overlap and discard the slot.
    CHECK(reassembler.process(frames[0], srcLink(), dstLink(), output) ==
          Status::Incomplete);
    for (std::size_t i = 1; i + 1 < frames.size(); ++i) {
        reassembler.process(frames[i], srcLink(), dstLink(), output);
    }
    CHECK(reassembler.process(frames[1], srcLink(), dstLink(), output) ==
          Status::Overlap);
    CHECK_EQ(reassembler.activeSlots(), 0U);
}

TEST_CASE(CraftedOverlapBySize) {
    const Bytes datagram = makeDatagram(250);
    Fragmenter fragmenter(FragmentConfig{72, 41});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(datagram, frames) == Status::Ok);

    auto clock = makeClock();
    Reassembler reassembler(clock);
    Bytes output;
    ReasmKey key{srcLink(), dstLink(), 41,
                 static_cast<uint16_t>(datagram.size())};

    // Deliver every legitimate fragment except the final short one so that
    // all full-size grid slots become occupied.
    for (std::size_t i = 0; i + 1 < frames.size(); ++i) {
        CHECK(reassembler.process(frames[i], srcLink(), dstLink(), output) ==
              Status::Incomplete);
    }
    const ReassemblySlot* slot = reassembler.findSlot(key);
    CHECK(slot != nullptr);
    const std::size_t grid = slot->grid;

    // Craft a full grid-sized FRAGN. Every full-size slot is already taken and
    // the deterministic tail span is shorter than a grid, so there is no legal
    // placement: the receiver must reject it as an overlap and drop the slot.
    Bytes evil;
    const uint16_t size = static_cast<uint16_t>(datagram.size());
    evil.push_back(kFragnDispatch |
                   static_cast<uint8_t>((size >> 8) & 0x07));
    evil.push_back(static_cast<uint8_t>(size & 0xFF));
    evil.push_back(0);
    evil.push_back(41);
    evil.insert(evil.end(), grid, 0xAB);
    CHECK(reassembler.process(evil, srcLink(), dstLink(), output) ==
          Status::Overlap);
    CHECK_EQ(reassembler.activeSlots(), 0U);
}

TEST_CASE(OversizeDatagramRejected) {
    Fragmenter fragmenter(FragmentConfig{96, 0});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(makeDatagram(2048), frames) == Status::Oversize);

    Reassembler reassembler;
    Bytes output;
    Bytes frame;
    frame.push_back(kFrag1Dispatch | 0x07);
    frame.push_back(0xFF);  // datagram_size = 2047
    frame.push_back(0);
    frame.push_back(1);
    frame.insert(frame.end(), 64, 0);
    // Payload must not exceed the declared datagram size.
    CHECK(reassembler.process(frame, srcLink(), dstLink(), output) ==
          Status::Incomplete);

    Bytes bad = frame;
    bad.insert(bad.end(), 2000, 0);  // payload now exceeds declared size
    CHECK(reassembler.process(bad, srcLink(), dstLink(), output) ==
          Status::Oversize);
}

TEST_CASE(SixtySecondTimeoutReclaimsSlots) {
    const Bytes datagram = makeDatagram(200);
    Fragmenter fragmenter(FragmentConfig{80, 51});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(datagram, frames) == Status::Ok);

    auto clock = makeClock();
    Reassembler reassembler(clock);
    Bytes output;
    CHECK(reassembler.process(frames[0], srcLink(), dstLink(), output) ==
          Status::Incomplete);
    CHECK_EQ(reassembler.activeSlots(), 1U);

    clock->advance(59999);
    reassembler.purgeExpired();
    CHECK_EQ(reassembler.activeSlots(), 1U);

    clock->advance(1);  // 60 seconds total
    reassembler.purgeExpired();
    CHECK_EQ(reassembler.activeSlots(), 0U);

    // After reclamation the late FRAGN cannot anchor without a FRAG1.
    Status late = reassembler.process(frames[1], srcLink(), dstLink(), output);
    CHECK(late == Status::Incomplete);
}

TEST_CASE(GridSpacingRespected) {
    const Bytes datagram = makeDatagram(400);
    Fragmenter fragmenter(FragmentConfig{100, 61});
    std::vector<Bytes> frames;
    CHECK(fragmenter.fragment(datagram, frames) == Status::Ok);
    for (std::size_t i = 0; i + 1 < frames.size(); ++i) {
        CHECK((frames[i].size() - kFragHeaderSize) % 8 == 0);
    }
}

int main() {
    RUN_TESTS;
}
