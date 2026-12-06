#pragma once

#include "wtx/disk.hpp"
#include "wtx/hazard.hpp"
#include "wtx/page.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace wtx {

class EvictionServer;

struct Config {
  std::uint64_t cache_bytes = 64ull << 20;
  std::uint64_t page_max_bytes = 4096;
  // Memory watermarks as fractions of cache_bytes.
  double eviction_trigger = 0.80;
  double eviction_target = 0.70;
  // Dirty-watermark fractions of cache_bytes. When dirty bytes exceed the
  // trigger, application writer threads start helping with eviction until
  // the dirty fraction drops back to the target.
  double eviction_dirty_trigger = 0.05;
  double eviction_dirty_target = 0.02;
  // Urgent-queue classification.
  std::uint64_t urgent_update_count = 64;
  double urgent_page_dirty_ratio = 0.5;
  // How many pages an application thread evicts per assist call.
  std::size_t app_evict_batch = 8;
};

// Embeddable transactional B+tree store: a two-level tree (immutable
// copy-on-write root index -> leaf pages) with hazard-pointer protected
// traversal, lock-free update chains, reconciliation with page splits and a
// two-tier eviction scheduler.
class Engine {
public:
  explicit Engine(Config cfg);
  ~Engine();
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  bool get(const std::string& key, std::string* out);
  std::vector<std::pair<std::string, std::string>>
  scan(const std::string& lo, const std::string& hi, std::size_t limit);
  void put(const std::string& key, const std::string& value);
  void remove(const std::string& key);

  void start_eviction();
  void stop_eviction();
  // Runs eviction passes until both watermarks are at or below target.
  void settle();

  const Stats& stats() const { return stats_; }
  const Config& config() const { return cfg_; }
  HazardRegistry& registry() { return reg_; }

  std::size_t leaf_count();
  std::uint64_t root_version() const {
    return root_.version.load(std::memory_order_acquire);
  }

  // Test hooks.
  bool debug_reconcile_leaf(const std::string& key);
  Page* debug_leaf_page(const std::string& key);
  void debug_evict_all();

  std::uint64_t mem_target_bytes() const { return mem_target_; }
  std::uint64_t dirty_target_bytes() const { return dirty_target_bytes_; }
  std::uint64_t dirty_trigger_bytes() const { return dirty_trigger_bytes_; }

private:
  friend class EvictionServer;
  friend ReconcileResult reconcile_page(Engine& eng, PageRef* ref, Page* p,
                                        const HazardRegistry::Guard* exempt);

  PageRef* find_leaf(IndexArray* idx, const std::string& key);
  Page* page_in(PageRef* ref);
  void update(const std::string& key, const std::string& value, bool tombstone);
  void maybe_app_evict();
  void touch(Page* p);
  void reclaim();
  std::size_t retire_count();

  template <typename T>
  void retire(const T* p) {
    std::lock_guard<std::mutex> lk(retire_mtx_);
    retire_.push_back({p, [](const void* q) { delete static_cast<const T*>(q); }});
  }

  Config cfg_;
  HazardRegistry reg_;
  DiskManager disk_;
  InternalPage root_;
  Stats stats_;
  std::uint64_t mem_trigger_ = 0;
  std::uint64_t mem_target_ = 0;
  std::uint64_t dirty_trigger_bytes_ = 0;
  std::uint64_t dirty_target_bytes_ = 0;
  std::atomic<std::uint64_t> next_page_id_{1};

  struct RetireEntry {
    const void* ptr;
    void (*deleter)(const void*);
  };
  std::mutex retire_mtx_;
  std::vector<RetireEntry> retire_;

  std::unique_ptr<EvictionServer> server_;
};

} // namespace wtx
