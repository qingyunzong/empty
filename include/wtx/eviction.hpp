#pragma once

#include "wtx/engine.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace wtx {

// Eviction score in [0, 1]: higher means "evict first". Combines the page's
// dirty-byte share, the staleness of its read generation and its memory
// footprint relative to the target page size.
double eviction_score(const Config& cfg, std::uint64_t update_bytes,
                      std::uint64_t image_bytes, std::uint64_t read_gen,
                      std::uint64_t now_gen, std::uint64_t footprint);

// Urgent-queue classification: overlong update chains or pages whose dirty
// bytes dominate their image are evicted ahead of everything else.
bool is_urgent(const Config& cfg, std::uint64_t update_count,
               std::uint64_t update_bytes, std::uint64_t image_bytes);

// Background eviction server with a two-tier candidate queue (urgent +
// normal). Also exposes assist(), which application writer threads call when
// the dirty watermark exceeds eviction_dirty_trigger.
class EvictionServer {
public:
  explicit EvictionServer(Engine& eng);
  ~EvictionServer();
  EvictionServer(const EvictionServer&) = delete;
  EvictionServer& operator=(const EvictionServer&) = delete;

  void start();
  void stop();

  // One pass: reclaim retired objects, then (if above trigger watermarks)
  // collect candidates and evict until back below target watermarks.
  void run_once();

  // Evicts until both watermarks are at or below target, ignoring triggers.
  void drain();

  // Application-thread eviction: evicts up to max_pages pages while the
  // dirty watermark stays above target. Returns the number of pages evicted.
  std::size_t assist(std::size_t max_pages);

  // Test hook: evict every page that can be evicted, ignoring watermarks.
  void evict_all();

  // A candidate keeps the ref alive via shared_ptr; the page pointer is
  // re-loaded and hazard-protected at eviction time.
  struct Candidate {
    std::shared_ptr<PageRef> ref;
    double score;
    std::uint64_t parent_version; // split-dependency guard
  };

  std::size_t queued() const;

private:
  void collect();
  bool pop_candidate(Candidate* out);
  bool evict_one(const Candidate& c);
  void evict_until_below_targets();

  Engine& eng_;
  std::atomic<bool> stop_{false};
  std::thread th_;
  mutable std::mutex q_mtx_;
  std::vector<Candidate> urgent_;
  std::vector<Candidate> normal_;
  std::mutex assist_mtx_;
};

} // namespace wtx
