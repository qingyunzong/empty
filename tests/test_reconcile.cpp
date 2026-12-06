#include "wtx/engine.hpp"
#include "wtx/eviction.hpp"

#include <cassert>
#include <cstdio>
#include <string>

using wtx::Config;
using wtx::Engine;

static Config test_config() {
  Config cfg;
  cfg.cache_bytes = 1ull << 20;
  cfg.page_max_bytes = 512;
  // Keep watermarks high so nothing evicts spontaneously in these tests.
  cfg.eviction_trigger = 0.99;
  cfg.eviction_target = 0.98;
  cfg.eviction_dirty_trigger = 0.99;
  cfg.eviction_dirty_target = 0.98;
  return cfg;
}

static std::string key_of(int i) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "k%05d", i);
  return buf;
}

static std::string val_of(int i) {
  return "v" + std::to_string(i) + std::string(40, 'x');
}

static void test_split_and_integrity() {
  Engine eng(test_config());
  constexpr int kKeys = 300;
  for (int i = 0; i < kKeys; ++i) {
    eng.put(key_of(i), val_of(i));
  }
  assert(eng.leaf_count() == 1);
  const std::uint64_t v0 = eng.root_version();
  assert(eng.debug_reconcile_leaf(key_of(0)));
  assert(eng.stats().pages_split.load() >= 1);
  assert(eng.leaf_count() > 1);
  assert(eng.root_version() > v0);
  assert(eng.stats().dirty_bytes.load() == 0);
  // Every key must still be readable with the exact value.
  std::string out;
  for (int i = 0; i < kKeys; ++i) {
    assert(eng.get(key_of(i), &out));
    assert(out == val_of(i));
  }
  // Range scan across the split leaves must return everything, sorted.
  auto rows = eng.scan("", "", 1000);
  assert(rows.size() == static_cast<std::size_t>(kKeys));
  for (int i = 0; i < kKeys; ++i) {
    assert(rows[static_cast<std::size_t>(i)].first == key_of(i));
    assert(rows[static_cast<std::size_t>(i)].second == val_of(i));
  }
  std::puts("ok: oversized update chain splits and stays readable");
}

static void test_hazard_conflict_aborts() {
  Engine eng(test_config());
  for (int i = 0; i < 50; ++i) {
    eng.put(key_of(i), val_of(i));
  }
  wtx::Page* p = eng.debug_leaf_page(key_of(0));
  assert(p != nullptr);
  const std::uint64_t splits_before = eng.stats().pages_split.load();
  const std::uint64_t aborts_before = eng.stats().hazard_aborts.load();
  {
    auto guard = eng.registry().acquire();
    guard.protect(p);
    // Reconciliation must gracefully give up while we reference the page.
    assert(!eng.debug_reconcile_leaf(key_of(0)));
    assert(eng.stats().hazard_aborts.load() > aborts_before);
    assert(eng.stats().pages_split.load() == splits_before);
    assert(eng.debug_leaf_page(key_of(0)) == p); // state rolled back
  }
  // After releasing the hazard pointer it succeeds.
  assert(eng.debug_reconcile_leaf(key_of(0)));
  std::string out;
  for (int i = 0; i < 50; ++i) {
    assert(eng.get(key_of(i), &out));
    assert(out == val_of(i));
  }
  std::puts("ok: hazard conflict aborts reconcile and rolls back");
}

static void test_tombstones_and_disk_roundtrip() {
  Engine eng(test_config());
  constexpr int kKeys = 200;
  for (int i = 0; i < kKeys; ++i) {
    eng.put(key_of(i), val_of(i));
  }
  for (int i = 0; i < kKeys; i += 2) {
    eng.remove(key_of(i));
  }
  // Force everything through reconciliation/split and out to "disk".
  eng.debug_evict_all();
  assert(eng.stats().disk_writes.load() > 0);
  std::string out;
  for (int i = 0; i < kKeys; ++i) {
    const bool found = eng.get(key_of(i), &out);
    if (i % 2 == 0) {
      assert(!found);
    } else {
      assert(found);
      assert(out == val_of(i));
    }
  }
  assert(eng.stats().disk_reads.load() > 0); // pages came back from disk
  // Scan must skip tombstoned keys.
  auto rows = eng.scan("", "", 1000);
  assert(rows.size() == static_cast<std::size_t>(kKeys / 2));
  for (const auto& kv : rows) {
    const int idx = std::stoi(kv.first.substr(1));
    assert(idx % 2 == 1);
  }
  std::puts("ok: tombstones and disk round-trip preserve data");
}

static void test_update_after_split() {
  Engine eng(test_config());
  constexpr int kKeys = 400;
  for (int i = 0; i < kKeys; ++i) {
    eng.put(key_of(i), val_of(i));
  }
  assert(eng.debug_reconcile_leaf(key_of(0)));
  const std::size_t leaves = eng.leaf_count();
  assert(leaves > 1);
  // Update keys that now live in different split children.
  for (int i = 0; i < kKeys; ++i) {
    eng.put(key_of(i), "updated-" + std::to_string(i));
  }
  eng.debug_evict_all();
  std::string out;
  for (int i = 0; i < kKeys; ++i) {
    assert(eng.get(key_of(i), &out));
    assert(out == "updated-" + std::to_string(i));
  }
  std::puts("ok: updates land correctly after splits + eviction");
}

int main() {
  test_split_and_integrity();
  test_hazard_conflict_aborts();
  test_tombstones_and_disk_roundtrip();
  test_update_after_split();
  std::puts("test_reconcile: all passed");
  return 0;
}
