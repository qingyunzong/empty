#include <cstdint>

#include "srtp/replay_window.hpp"
#include "test_framework.hpp"

using namespace srtp;

template <std::size_t Bits>
void replayBasicAndDuplicates() {
  ReplayWindow<Bits> window;
  CHECK(!window.initialized());
  CHECK(window.check(1000));  // empty window accepts anything
  window.add(1000);
  CHECK(window.initialized());
  CHECK_EQ(window.top(), uint64_t{1000});
  CHECK(window.marked(1000));
  CHECK(!window.check(1000));  // exact replay

  CHECK(window.check(999));
  window.add(999);
  CHECK(!window.check(999));
  CHECK(window.marked(999));

  // A newer index shifts the window; the old top remains marked at age 1.
  window.add(1002);
  CHECK_EQ(window.top(), uint64_t{1002});
  CHECK(window.marked(1002));
  CHECK(window.marked(1000));  // age 2
  CHECK(window.marked(999));   // age 3
  CHECK(!window.check(1002));
  CHECK(!window.check(1000));
}

TEST_CASE("ReplayWindow<64> basic duplicate detection") {
  replayBasicAndDuplicates<64>();
}

TEST_CASE("ReplayWindow<128> basic duplicate detection") {
  replayBasicAndDuplicates<128>();
}

TEST_CASE("ReplayWindow<64> sliding eviction") {
  ReplayWindow<64> window;
  window.add(100);
  window.add(163);  // shift 63; index 100 now age 63
  CHECK(window.marked(100));
  CHECK(!window.check(100));  // already marked
  window.add(164);            // shift 1; index 100 now age 64 -> evicted
  CHECK(!window.check(100));  // outside window
  CHECK(!window.marked(100));
  CHECK(window.marked(163));  // shifted to age 1
}

TEST_CASE("ReplayWindow<128> sliding eviction and out-of-order marks") {
  ReplayWindow<128> window;
  window.add(1000);
  // Out-of-order arrivals within the window.
  window.add(990);
  window.add(995);
  window.add(1000);  // duplicate add is idempotent for marking
  CHECK(!window.check(990));
  CHECK(!window.check(995));
  CHECK(!window.check(1000));
  CHECK(window.check(989));

  // Jump far ahead: the whole old window is discarded.
  window.add(1000 + 500);
  CHECK(!window.check(1000));  // age 500 >= 128
  CHECK(!window.check(1500));  // the new top itself is marked
  CHECK(window.check(1499));   // age 1, unmarked -> fresh
}

TEST_CASE("ReplayWindow reset clears state") {
  ReplayWindow<128> window;
  window.add(42);
  CHECK(!window.check(42));
  window.reset();
  CHECK(!window.initialized());
  CHECK(window.check(42));
  window.add(7);
  CHECK_EQ(window.top(), uint64_t{7});
}
