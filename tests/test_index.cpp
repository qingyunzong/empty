#include <cstdint>

#include "srtp/srtp.hpp"
#include "test_framework.hpp"

using namespace srtp;

TEST_CASE("Appendix A forward wrap when s_l in upper half") {
  // s_l = 0xFFFF, new SEQ = 0x0000: s_l - 32768 = 32767 > 0 -> ROC + 1.
  IndexEstimate estimate = estimatePacketIndex(0x0000, 0xFFFF, 0);
  CHECK_EQ(estimate.rolloverValue, uint32_t{1});
  CHECK_EQ(estimate.packetIndex, uint64_t{65536});

  // SEQ = 0x0001 still belongs to the new ROC.
  estimate = estimatePacketIndex(0x0001, 0xFFFF, 0);
  CHECK_EQ(estimate.rolloverValue, uint32_t{1});
  CHECK_EQ(estimate.packetIndex, uint64_t{65537});
}

TEST_CASE("Appendix A delayed high SEQ after low s_l uses ROC-1") {
  // The canonical RFC/Cisco example: s_l = 3, SEQ = 0xFFFF with ROC = 1.
  IndexEstimate estimate = estimatePacketIndex(0xFFFF, 0x0003, 1);
  CHECK_EQ(estimate.rolloverValue, uint32_t{0});
  CHECK_EQ(estimate.packetIndex, uint64_t{0xFFFF});

  // s_l = 10, SEQ = 0xFFFD, ROC = 5 -> v = 4, i = 4*65536 + 65533.
  estimate = estimatePacketIndex(0xFFFD, 0x000A, 5);
  CHECK_EQ(estimate.rolloverValue, uint32_t{4});
  CHECK_EQ(estimate.packetIndex, uint64_t{4 * 65536u + 0xFFFDu});
}

TEST_CASE("Appendix A same ROC branches") {
  // Low half, modest forward jump stays in ROC.
  IndexEstimate estimate = estimatePacketIndex(30000, 100, 7);
  CHECK_EQ(estimate.rolloverValue, uint32_t{7});
  CHECK_EQ(estimate.packetIndex, uint64_t{7 * 65536u + 30000u});

  // Late/out-of-order low SEQ relative to low s_l stays in ROC.
  estimate = estimatePacketIndex(50, 100, 7);
  CHECK_EQ(estimate.rolloverValue, uint32_t{7});
  CHECK_EQ(estimate.packetIndex, uint64_t{7 * 65536u + 50u});

  // Upper half with nearby SEQ stays in ROC.
  estimate = estimatePacketIndex(65000, 65500, 2);
  CHECK_EQ(estimate.rolloverValue, uint32_t{2});
  CHECK_EQ(estimate.packetIndex, uint64_t{2 * 65536u + 65000u});
}

TEST_CASE("Appendix A exact 32768 boundary ties choose current ROC") {
  // s_l = 0, SEQ = 32768: difference exactly 32768 is not > 32768.
  IndexEstimate estimate = estimatePacketIndex(32768, 0, 0);
  CHECK_EQ(estimate.rolloverValue, uint32_t{0});

  // s_l = 32768, SEQ = 0: s_l - 32768 = 0 is not > SEQ 0.
  estimate = estimatePacketIndex(0, 32768, 0);
  CHECK_EQ(estimate.rolloverValue, uint32_t{0});

  // One step beyond the boundary in the upper branch advances ROC.
  estimate = estimatePacketIndex(0, 32769, 0);
  CHECK_EQ(estimate.rolloverValue, uint32_t{1});

  // Exactly at the boundary in the low branch stays on ROC.
  estimate = estimatePacketIndex(32769, 1, 3);  // SEQ - s_l == 32768
  CHECK_EQ(estimate.rolloverValue, uint32_t{3});

  // One step beyond the boundary in the low branch goes to ROC-1.
  estimate = estimatePacketIndex(32770, 1, 3);  // SEQ - s_l == 32769
  CHECK_EQ(estimate.rolloverValue, uint32_t{2});
}

TEST_CASE("Appendix A ROC=0 ROC-1 underflow is modular and safe") {
  // Would compute ROC - 1 == -1 in signed arithmetic; the library must map
  // it to (ROC-1) mod 2^32 = 0xFFFFFFFF and keep the 48-bit index in range.
  IndexEstimate estimate = estimatePacketIndex(0xFFFF, 0x0003, 0);
  CHECK_EQ(estimate.rolloverValue, uint32_t{0xFFFFFFFFu});
  CHECK_EQ(estimate.packetIndex, uint64_t{0xFFFFFFFFFFFFULL});
  CHECK(estimate.packetIndex <= 0x0000FFFFFFFFFFFFULL);

  // The update classifier treats this as PreviousRoc and must not move ROC.
  CHECK(classifyRocUpdate(0, estimate.rolloverValue) ==
        RocUpdateKind::PreviousRoc);

  RocTracker tracker;
  tracker.initialize(0x0003, 0);
  const IndexEstimate weird = tracker.estimate(0xFFFF);
  tracker.commit(0xFFFF, weird);
  CHECK_EQ(tracker.rolloverCounter(), uint32_t{0});
  CHECK_EQ(tracker.highestSequence(), uint16_t{0x0003});
}

TEST_CASE("RocTracker follows ordered 0xFFFE to 0x0001 wrap") {
  RocTracker tracker;
  tracker.initialize(0xFFFE, 0);

  IndexEstimate e = tracker.estimate(0xFFFF);
  CHECK_EQ(e.rolloverValue, uint32_t{0});
  tracker.commit(0xFFFF, e);
  CHECK_EQ(tracker.highestSequence(), uint16_t{0xFFFF});
  CHECK_EQ(tracker.rolloverCounter(), uint32_t{0});

  e = tracker.estimate(0x0000);
  CHECK_EQ(e.rolloverValue, uint32_t{1});
  CHECK_EQ(e.packetIndex, uint64_t{65536});
  tracker.commit(0x0000, e);
  CHECK_EQ(tracker.highestSequence(), uint16_t{0});
  CHECK_EQ(tracker.rolloverCounter(), uint32_t{1});

  e = tracker.estimate(0x0001);
  CHECK_EQ(e.rolloverValue, uint32_t{1});
  tracker.commit(0x0001, e);
  CHECK_EQ(tracker.highestSequence(), uint16_t{1});
  CHECK_EQ(tracker.rolloverCounter(), uint32_t{1});

  // A delayed 0xFFFD from ROC 0 after the wrap maps to ROC-1 and does not
  // regress the verified state.
  e = tracker.estimate(0xFFFD);
  CHECK_EQ(e.rolloverValue, uint32_t{0});
  CHECK_EQ(e.packetIndex, uint64_t{0xFFFD});
  tracker.commit(0xFFFD, e);
  CHECK_EQ(tracker.highestSequence(), uint16_t{1});
  CHECK_EQ(tracker.rolloverCounter(), uint32_t{1});
}

TEST_CASE("RocTracker same-ROC out-of-order keeps highest SEQ") {
  RocTracker tracker;
  tracker.initialize(100, 0);
  IndexEstimate e = tracker.estimate(200);
  tracker.commit(200, e);
  CHECK_EQ(tracker.highestSequence(), uint16_t{200});

  e = tracker.estimate(150);  // late but inside the same ROC
  CHECK_EQ(e.rolloverValue, uint32_t{0});
  tracker.commit(150, e);
  CHECK_EQ(tracker.highestSequence(), uint16_t{200});
}
