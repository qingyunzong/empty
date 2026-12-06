#include "wtx/engine.hpp"
#include "wtx/eviction.hpp"

#include <cassert>
#include <cstdio>
#include <string>

using wtx::Config;
using wtx::Engine;

static void test_scoring_order() {
  Config cfg;
  cfg.page_max_bytes = 4096;
  // Dirtier pages score higher.
  const double clean = wtx::eviction_score(cfg, 0, 4096, 5, 10, 4096);
  const double dirty = wtx::eviction_score(cfg, 2048, 4096, 5, 10, 6144);
  assert(dirty > clean);
  // Staler read generation scores higher.
  const double fresh = wtx::eviction_score(cfg, 0, 4096, 10, 10, 4096);
  assert(clean > fresh);
  // Bigger footprint scores higher (all else equal).
  const double small = wtx::eviction_score(cfg, 0, 1024, 5, 10, 1024);
  assert(clean > small);
  std::puts("ok: eviction score orders dirty/stale/large pages first");
}

static void test_urgent_classification() {
  Config cfg;
  cfg.urgent_update_count = 16;
  cfg.urgent_page_dirty_ratio = 0.5;
  // Overlong update chain -> urgent.
  assert(wtx::is_urgent(cfg, 16, 100, 100000));
  // Dirty bytes dominating the page -> urgent.
  assert(wtx::is_urgent(cfg, 2, 600, 500));
  // Ordinary page -> normal queue.
  assert(!wtx::is_urgent(cfg, 2, 100, 10000));
  std::puts("ok: urgent queue classification");
}

static std::string key_of(int i) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "k%06d", i);
  return buf;
}

static void test_dirty_watermark_app_eviction() {
  Config cfg;
  cfg.cache_bytes = 64 * 1024;
  cfg.page_max_bytes = 1024;
  cfg.eviction_trigger = 0.90;
  cfg.eviction_target = 0.80;
  cfg.eviction_dirty_trigger = 0.05; // 3.2 KB
  cfg.eviction_dirty_target = 0.02;  // 1.28 KB
  cfg.urgent_update_count = 8;
  Engine eng(cfg);
  // No background server: only application-thread eviction can act.
  const std::string value(90, 'v');
  constexpr int kKeys = 1500;
  for (int i = 0; i < kKeys; ++i) {
    eng.put(key_of(i), value);
  }
  const std::uint64_t trigger = eng.dirty_trigger_bytes();
  assert(eng.stats().app_assists.load() > 0);
  assert(eng.stats().app_assist_evictions.load() > 0);
  // The dirty watermark must have been pushed back under control by the
  // application threads themselves.
  assert(eng.stats().dirty_bytes.load() <= trigger);
  assert(eng.stats().peak_dirty_bytes.load() < trigger * 4);
  // Reconciliation + splits must have happened to clean the pages.
  assert(eng.stats().pages_reconciled.load() > 0);
  assert(eng.stats().pages_split.load() > 0);
  std::puts("ok: dirty trigger engages application-thread eviction");
}

static void test_clean_eviction_and_reload() {
  Config cfg;
  cfg.cache_bytes = 32 * 1024;
  cfg.page_max_bytes = 1024;
  cfg.eviction_trigger = 0.90;
  cfg.eviction_target = 0.80;
  cfg.eviction_dirty_trigger = 0.99;
  cfg.eviction_dirty_target = 0.98;
  Engine eng(cfg);
  constexpr int kKeys = 300;
  for (int i = 0; i < kKeys; ++i) {
    eng.put(key_of(i), "value-" + std::to_string(i));
  }
  eng.debug_evict_all();
  assert(eng.stats().pages_evicted.load() > 0);
  // Data must survive eviction: reads transparently page back in.
  std::string out;
  for (int i = 0; i < kKeys; ++i) {
    assert(eng.get(key_of(i), &out));
    assert(out == "value-" + std::to_string(i));
  }
  assert(eng.stats().disk_reads.load() > 0);
  std::puts("ok: evicted pages reload from disk without data loss");
}

static void test_hazard_blocks_clean_eviction() {
  Config cfg;
  cfg.cache_bytes = 1ull << 20;
  cfg.page_max_bytes = 1024;
  cfg.eviction_trigger = 0.99;
  cfg.eviction_target = 0.98;
  cfg.eviction_dirty_trigger = 0.99;
  cfg.eviction_dirty_target = 0.98;
  Engine eng(cfg);
  for (int i = 0; i < 100; ++i) {
    eng.put(key_of(i), "v" + std::to_string(i));
  }
  assert(eng.debug_reconcile_leaf(key_of(0))); // make pages clean
  wtx::Page* p = eng.debug_leaf_page(key_of(0));
  assert(p != nullptr);
  const std::uint64_t evicted_before = eng.stats().pages_evicted.load();
  {
    auto guard = eng.registry().acquire();
    guard.protect(p);
    eng.debug_evict_all();
    // The protected page must not have been evicted.
    assert(eng.debug_leaf_page(key_of(0)) == p);
  }
  eng.debug_evict_all();
  assert(eng.stats().pages_evicted.load() > evicted_before);
  std::string out;
  for (int i = 0; i < 100; ++i) {
    assert(eng.get(key_of(i), &out));
  }
  std::puts("ok: hazard pointer blocks clean eviction until released");
}

int main() {
  test_scoring_order();
  test_urgent_classification();
  test_dirty_watermark_app_eviction();
  test_clean_eviction_and_reload();
  test_hazard_blocks_clean_eviction();
  std::puts("test_eviction: all passed");
  return 0;
}
