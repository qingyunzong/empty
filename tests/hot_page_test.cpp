#include "hot/hot_page.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    ++g_checks;                                                            \
    if (!(cond)) {                                                         \
      ++g_failures;                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
    }                                                                      \
  } while (0)

struct Row {
  std::uint32_t key;
  std::uint32_t val;
};

hot::Snapshot Snap(hot::TransactionId xmax) { return hot::Snapshot{1, xmax}; }

std::uint32_t ReadVal(const hot::ReadResult& r) {
  Row row{};
  std::memcpy(&row, r.payload, sizeof(row));
  return row.val;
}

struct Fixture {
  std::array<std::uint8_t, hot::kPageSize> buf{};
  hot::HotPage page;
  Fixture() : page(buf.data()) { hot::HotPage::Init(buf.data()); }
};

// Build a 4-version HOT chain rooted at the returned offset; versions carry
// val = 100..103 and xids 10/20/30/40.
hot::OffsetNumber MakeChain(hot::HotPage& page, std::uint32_t key) {
  Row row{key, 100};
  const hot::OffsetNumber root = page.Insert(&row, sizeof(row), 10);
  hot::OffsetNumber new_off = 0;
  for (std::uint32_t v = 101; v <= 103; ++v) {
    Row next{key, v};
    const hot::UpdateStatus st =
        page.Update(root, &next, sizeof(next), (v - 99) * 10, false, &new_off);
    CHECK(st == hot::UpdateStatus::kHot);
  }
  return root;
}

void TestHotUpdateFlagsAndChain() {
  Fixture f;
  Row row{1, 100};
  const hot::OffsetNumber root = f.page.Insert(&row, sizeof(row), 10);
  CHECK(root == 1);

  Row v2{1, 101};
  hot::OffsetNumber noff = 0;
  CHECK(f.page.Update(root, &v2, sizeof(v2), 20, false, &noff) ==
        hot::UpdateStatus::kHot);
  CHECK(noff == 2);

  const hot::TupleHeader* oldt = f.page.TupleAt(f.page.ItemId(root));
  CHECK((oldt->infomask & hot::kHeapHotUpdated) != 0);
  CHECK(oldt->xmax == 20);
  CHECK(oldt->ctid_off == 2);
  const hot::TupleHeader* newt = f.page.TupleAt(f.page.ItemId(noff));
  CHECK((newt->infomask & hot::kHeapOnlyTuple) != 0);
  CHECK(newt->xmin == 20);
  CHECK(newt->ctid_off == noff); // self: chain head
  CHECK(f.page.ItemId(root)->lp_flags == hot::LP_NORMAL); // root untouched
}

void TestMultiHopSnapshotReads() {
  Fixture f;
  const hot::OffsetNumber root = MakeChain(f.page, 7);
  CHECK(f.page.max_offset() == 4);

  // Snapshots at different horizons see exactly one version each.
  CHECK(ReadVal(f.page.GetVisible(root, Snap(15))) == 100);
  CHECK(ReadVal(f.page.GetVisible(root, Snap(25))) == 101);
  CHECK(ReadVal(f.page.GetVisible(root, Snap(35))) == 102);
  CHECK(ReadVal(f.page.GetVisible(root, Snap(45))) == 103);
  CHECK(f.page.GetVisible(root, Snap(5)).status == hot::ReadStatus::kInvisible);

  // Concurrent readers on a stable page (multi-hop walks racing each other).
  std::vector<std::thread> threads;
  std::array<int, 4> failures{};
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      const std::uint32_t want = 100 + static_cast<std::uint32_t>(t);
      const hot::Snapshot snap = Snap(static_cast<hot::TransactionId>(15 + 10 * t));
      for (int i = 0; i < 2000; ++i) {
        const hot::ReadResult r = f.page.GetVisible(root, snap);
        if (r.status != hot::ReadStatus::kVisible || ReadVal(r) != want) {
          ++failures[static_cast<std::size_t>(t)];
        }
      }
    });
  }
  for (auto& th : threads) th.join();
  for (int t = 0; t < 4; ++t) CHECK(failures[static_cast<std::size_t>(t)] == 0);
}

void TestCrossPageFallback() {
  Fixture f;
  Row row{1, 1};
  const hot::OffsetNumber root = f.page.Insert(&row, sizeof(row), 10);

  // Indexed column changed: no HOT even though space is available.
  hot::OffsetNumber noff = 0;
  Row v2{1, 2};
  CHECK(f.page.Update(root, &v2, sizeof(v2), 20, true, &noff) ==
        hot::UpdateStatus::kCrossPageNeeded);
  CHECK(noff == hot::kInvalidOffset);
  const hot::TupleHeader* oldt = f.page.TupleAt(f.page.ItemId(root));
  CHECK(oldt->xmax == 20);
  CHECK((oldt->infomask & hot::kHeapHotUpdated) == 0); // not a HOT update
  CHECK(oldt->ctid_off == hot::kInvalidOffset);        // new version off-page

  // Page full: non-indexed update degrades to cross-page too.
  Fixture g;
  std::array<char, 1000> payload{};
  hot::OffsetNumber big_root = 0;
  for (int i = 0; i < 8; ++i) {
    const hot::OffsetNumber o =
        g.page.Insert(payload.data(), static_cast<std::uint16_t>(payload.size()),
                      static_cast<hot::TransactionId>(10 + i));
    CHECK(o != hot::kInvalidOffset);
    if (i == 0) big_root = o;
  }
  const std::uint16_t free_before = g.page.free_space();
  CHECK(free_before < sizeof(hot::TupleHeader) + payload.size());
  CHECK(g.page.Update(big_root, payload.data(),
                      static_cast<std::uint16_t>(payload.size()), 99, false,
                      &noff) == hot::UpdateStatus::kCrossPageNeeded);
  CHECK(noff == hot::kInvalidOffset);
}

void TestPruneRedirectAndRecycle() {
  Fixture f;
  const hot::OffsetNumber root = MakeChain(f.page, 3);

  // oldest_xmin = 35: versions with xmax 20 and 30 are dead to everyone.
  const hot::PruneReport rep = f.page.Prune(35);
  CHECK(rep.chains_scanned == 1);
  CHECK(rep.redirects_created == 1);
  CHECK(rep.dead_roots == 0);
  CHECK(rep.line_pointers_recycled == 1); // offset 2 -> LP_UNUSED
  CHECK(rep.bytes_reclaimed > 0);

  const hot::ItemIdData* rid = f.page.ItemId(root);
  CHECK(rid->lp_flags == hot::LP_REDIRECT);
  CHECK(rid->lp_off == 3); // first version still visible to xid >= 35
  CHECK(f.page.ItemId(2)->lp_flags == hot::LP_UNUSED);
  CHECK(f.page.ItemId(3)->lp_flags == hot::LP_NORMAL);
  CHECK(f.page.ItemId(4)->lp_flags == hot::LP_NORMAL);

  // Index still points at root: one redirect hop, then chain walk.
  const hot::ReadResult r1 = f.page.GetVisible(root, Snap(45));
  CHECK(r1.status == hot::ReadStatus::kVisible);
  CHECK(ReadVal(r1) == 103);
  CHECK(r1.offset == 4);
  const hot::ReadResult r2 = f.page.GetVisible(root, Snap(35));
  CHECK(r2.status == hot::ReadStatus::kVisible);
  CHECK(ReadVal(r2) == 102);
  CHECK(r2.offset == 3);

  // Recycled slot is directly addressable as empty.
  CHECK(f.page.GetVisible(2, Snap(45)).status == hot::ReadStatus::kNotFound);
}

void TestChainBrokenDetection() {
  Fixture f;
  const hot::OffsetNumber root = MakeChain(f.page, 9);

  // Break the link out of version 2 (offset 3): point past pd_maxoff.
  f.page.TupleAt(f.page.ItemId(3))->ctid_off = 200;
  CHECK(f.page.GetVisible(root, Snap(45)).status == hot::ReadStatus::kChainBroken);
  // Snapshots satisfied before the break are unaffected.
  CHECK(ReadVal(f.page.GetVisible(root, Snap(25))) == 101);

  // Break into an LP_UNUSED slot.
  Fixture g;
  const hot::OffsetNumber groot = MakeChain(g.page, 9);
  g.page.TupleAt(g.page.ItemId(2))->ctid_off = 4;
  g.page.ItemId(4)->lp_flags = hot::LP_UNUSED;
  CHECK(g.page.GetVisible(groot, Snap(45)).status == hot::ReadStatus::kChainBroken);

  // Redirect target that is not LP_NORMAL.
  Fixture h;
  const hot::OffsetNumber hroot = MakeChain(h.page, 9);
  h.page.ItemId(hroot)->lp_flags = hot::LP_REDIRECT;
  h.page.ItemId(hroot)->lp_off = 2;
  h.page.ItemId(2)->lp_flags = hot::LP_UNUSED;
  CHECK(h.page.GetVisible(hroot, Snap(45)).status == hot::ReadStatus::kChainBroken);
}

void TestCompactionAndReuse() {
  Fixture f;
  // Three independent chains plus one singleton row.
  const hot::OffsetNumber r1 = MakeChain(f.page, 1);
  const hot::OffsetNumber r2 = MakeChain(f.page, 2);
  const hot::OffsetNumber r3 = MakeChain(f.page, 3);
  Row single{4, 900};
  const hot::OffsetNumber r4 = f.page.Insert(&single, sizeof(single), 50);
  CHECK(r4 == 13);

  // Kill chain r2 entirely.
  CHECK(f.page.Delete(r2, 60));

  const std::uint16_t free_before = f.page.free_space();
  // oldest_xmin = 70: r1/r3 keep only their head, r2 is dead to everyone.
  const hot::PruneReport rep = f.page.Prune(70);
  CHECK(rep.redirects_created == 2); // r1 and r3
  CHECK(rep.dead_roots == 1);        // r2 fully dead
  CHECK(f.page.free_space() > free_before);

  // Active OffsetNumbers still resolve to identical payloads after compaction.
  CHECK(ReadVal(f.page.GetVisible(r1, Snap(45))) == 103);
  CHECK(ReadVal(f.page.GetVisible(r3, Snap(45))) == 103);
  const hot::ReadResult alive = f.page.GetVisible(r4, Snap(100));
  CHECK(alive.status == hot::ReadStatus::kVisible);
  CHECK(ReadVal(alive) == 900);
  CHECK(f.page.ItemId(r2)->lp_flags == hot::LP_DEAD);

  // Recycled LP_UNUSED slots are reused by later inserts, and reclaimed
  // tuple space is available again (fragmentation repair).
  const std::uint16_t free_after_prune = f.page.free_space();
  Row extra{5, 777};
  const hot::OffsetNumber reused = f.page.Insert(&extra, sizeof(extra), 70);
  CHECK(reused != hot::kInvalidOffset);
  CHECK(reused <= 12); // recycled slot from pruned chains, not a fresh one
  CHECK(ReadVal(f.page.GetVisible(reused, Snap(100))) == 777);

  // A large insert that only fits because compaction produced contiguous
  // free space.
  const std::uint16_t avail = f.page.free_space();
  const std::uint16_t big_len =
      static_cast<std::uint16_t>(avail - sizeof(hot::TupleHeader) - sizeof(hot::ItemIdData));
  std::vector<char> big(big_len, 'x');
  CHECK(f.page.Insert(big.data(), big_len, 80) != hot::kInvalidOffset);
  CHECK(f.page.free_space() < free_after_prune);
}

void TestLpDeadProtectsIndexPointer() {
  Fixture f;
  const hot::OffsetNumber root = MakeChain(f.page, 11);
  CHECK(f.page.Delete(root, 50));

  const hot::PruneReport rep = f.page.Prune(100); // everything dead
  CHECK(rep.dead_roots == 1);
  CHECK(rep.redirects_created == 0);
  CHECK(rep.line_pointers_recycled == 3); // offsets 2..4 recycled

  // Root stays LP_DEAD (not LP_UNUSED): a dangling index entry resolves to a
  // tombstone instead of garbage or a reused slot.
  CHECK(f.page.ItemId(root)->lp_flags == hot::LP_DEAD);
  CHECK(f.page.GetVisible(root, Snap(200)).status == hot::ReadStatus::kDeadRoot);
  CHECK(f.page.ItemId(2)->lp_flags == hot::LP_UNUSED);

  // VACUUM has removed index entries: now the slot may be released.
  CHECK(f.page.RemoveDeadRoots() == 1);
  CHECK(f.page.ItemId(root)->lp_flags == hot::LP_UNUSED);
  CHECK(f.page.GetVisible(root, Snap(200)).status == hot::ReadStatus::kNotFound);
}

void TestUpdateGoesThroughChainHead() {
  Fixture f;
  const hot::OffsetNumber root = MakeChain(f.page, 21);
  // Updating via the root must version the head (offset 4), not the root.
  Row v5{21, 104};
  hot::OffsetNumber noff = 0;
  CHECK(f.page.Update(root, &v5, sizeof(v5), 50, false, &noff) ==
        hot::UpdateStatus::kHot);
  CHECK(noff == 5);
  const hot::TupleHeader* prev_head = f.page.TupleAt(f.page.ItemId(4));
  CHECK(prev_head->xmax == 50);
  CHECK((prev_head->infomask & hot::kHeapHotUpdated) != 0);
  CHECK(prev_head->ctid_off == 5);
  CHECK(ReadVal(f.page.GetVisible(root, Snap(55))) == 104);
  CHECK(ReadVal(f.page.GetVisible(root, Snap(45))) == 103);
}

} // namespace

int main() {
  TestHotUpdateFlagsAndChain();
  TestMultiHopSnapshotReads();
  TestCrossPageFallback();
  TestPruneRedirectAndRecycle();
  TestChainBrokenDetection();
  TestCompactionAndReuse();
  TestLpDeadProtectsIndexPointer();
  TestUpdateGoesThroughChainHead();

  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
