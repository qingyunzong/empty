#include "wtx/eviction.hpp"

#include "wtx/reconcile.hpp"

#include <algorithm>
#include <chrono>

namespace wtx {

double eviction_score(const Config& cfg, std::uint64_t update_bytes,
                      std::uint64_t image_bytes, std::uint64_t read_gen,
                      std::uint64_t now_gen, std::uint64_t footprint) {
  const double total =
          static_cast<double>(image_bytes + update_bytes) + 1.0;
  const double dirty_frac = static_cast<double>(update_bytes) / total;
  const std::uint64_t lag = now_gen > read_gen ? now_gen - read_gen : 0;
  const double staleness = static_cast<double>(lag > 10 ? 10 : lag) / 10.0;
  const double size_frac =
      static_cast<double>(footprint) /
      (static_cast<double>(cfg.page_max_bytes) + 1.0);
  const double clamped_size = size_frac > 1.0 ? 1.0 : size_frac;
  return 0.5 * dirty_frac + 0.3 * staleness + 0.2 * clamped_size;
}

bool is_urgent(const Config& cfg, std::uint64_t update_count,
               std::uint64_t update_bytes, std::uint64_t image_bytes) {
  if (update_count >= cfg.urgent_update_count) {
    return true;
  }
  const double total =
          static_cast<double>(image_bytes + update_bytes) + 1.0;
  return static_cast<double>(update_bytes) / total >=
         cfg.urgent_page_dirty_ratio;
}

EvictionServer::EvictionServer(Engine& eng) : eng_(eng) {}

EvictionServer::~EvictionServer() { stop(); }

void EvictionServer::start() {
  if (th_.joinable()) {
    return;
  }
  stop_.store(false, std::memory_order_release);
  th_ = std::thread([this] {
    while (!stop_.load(std::memory_order_acquire)) {
      run_once();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
}

void EvictionServer::stop() {
  stop_.store(true, std::memory_order_release);
  if (th_.joinable()) {
    th_.join();
  }
}

void EvictionServer::run_once() {
  eng_.reclaim();
  if (eng_.stats_.mem_bytes.load(std::memory_order_relaxed) <=
          eng_.mem_trigger_ &&
      eng_.stats_.dirty_bytes.load(std::memory_order_relaxed) <=
          eng_.dirty_trigger_bytes_) {
    return;
  }
  collect();
  evict_until_below_targets();
}

void EvictionServer::drain() {
  for (std::size_t i = 0; i < 100000; ++i) {
    eng_.reclaim();
    if (eng_.stats_.mem_bytes.load(std::memory_order_relaxed) <=
            eng_.mem_target_ &&
        eng_.stats_.dirty_bytes.load(std::memory_order_relaxed) <=
            eng_.dirty_target_bytes_) {
      return;
    }
    collect();
    evict_until_below_targets();
  }
}

std::size_t EvictionServer::assist(std::size_t max_pages) {
  // Serialize concurrent assistants so application threads don't stampede
  // the same candidates.
  std::lock_guard<std::mutex> serialize(assist_mtx_);
  std::size_t done = 0;
  std::size_t attempts = 0;
  const std::size_t max_attempts = max_pages * 8 + 8;
  while (done < max_pages && attempts < max_attempts &&
         eng_.stats_.dirty_bytes.load(std::memory_order_relaxed) >
             eng_.dirty_target_bytes_) {
    Candidate c;
    if (!pop_candidate(&c)) {
      collect();
      if (!pop_candidate(&c)) {
        break;
      }
    }
    ++attempts;
    if (evict_one(c)) {
      ++done;
    }
  }
  eng_.stats_.app_assist_evictions.fetch_add(done, std::memory_order_relaxed);
  return done;
}

void EvictionServer::evict_all() {
  for (std::size_t round = 0; round < 10000; ++round) {
    collect();
    Candidate c;
    bool any = false;
    while (pop_candidate(&c)) {
      if (evict_one(c)) {
        any = true;
      }
    }
    eng_.reclaim();
    if (!any) {
      break;
    }
  }
}

std::size_t EvictionServer::queued() const {
  std::lock_guard<std::mutex> lk(q_mtx_);
  return urgent_.size() + normal_.size();
}

void EvictionServer::collect() {
  const std::uint64_t gen =
      eng_.stats_.gen.fetch_add(1, std::memory_order_acq_rel) + 1;
  auto guard = eng_.reg_.acquire();
  IndexArray* idx = eng_.root_.index.load(std::memory_order_acquire);
  guard.protect(idx);
  if (eng_.root_.index.load(std::memory_order_acquire) != idx) {
    return;
  }
  const std::uint64_t ver = eng_.root_.version.load(std::memory_order_acquire);
  auto page_guard = eng_.reg_.acquire();
  std::vector<Candidate> urgent;
  std::vector<Candidate> normal;
  for (const auto& rp : idx->refs) {
    PageRef* ref = rp.get();
    if (ref->state.load(std::memory_order_acquire) != RefState::kMem) {
      continue;
    }
    Page* p = ref->page.load(std::memory_order_acquire);
    if (p == nullptr) {
      continue;
    }
    // Protect the page while reading its stats; it may be unlinked and
    // reclaimed concurrently by another evictor.
    page_guard.protect(p);
    if (ref->page.load(std::memory_order_acquire) != p) {
      continue;
    }
    const std::uint64_t ub = p->update_bytes.load(std::memory_order_relaxed);
    const std::uint64_t uc = p->update_count.load(std::memory_order_relaxed);
    const double score =
        eviction_score(eng_.cfg_, ub, p->image_bytes,
                       p->read_gen.load(std::memory_order_relaxed), gen,
                       p->footprint());
    const Candidate c{rp, score, ver};
    if (is_urgent(eng_.cfg_, uc, ub, p->image_bytes)) {
      urgent.push_back(c);
    } else {
      normal.push_back(c);
    }
  }
  const auto by_score = [](const Candidate& a, const Candidate& b) {
    return a.score < b.score;
  };
  std::sort(urgent.begin(), urgent.end(), by_score);
  std::sort(normal.begin(), normal.end(), by_score);
  std::lock_guard<std::mutex> lk(q_mtx_);
  urgent_ = std::move(urgent);
  normal_ = std::move(normal);
}

bool EvictionServer::pop_candidate(Candidate* out) {
  std::lock_guard<std::mutex> lk(q_mtx_);
  if (!urgent_.empty()) {
    *out = urgent_.back(); // highest score first
    urgent_.pop_back();
    return true;
  }
  if (!normal_.empty()) {
    *out = normal_.back();
    normal_.pop_back();
    return true;
  }
  return false;
}

void EvictionServer::evict_until_below_targets() {
  for (std::size_t i = 0; i < 100000; ++i) {
    if (eng_.stats_.mem_bytes.load(std::memory_order_relaxed) <=
            eng_.mem_target_ &&
        eng_.stats_.dirty_bytes.load(std::memory_order_relaxed) <=
            eng_.dirty_target_bytes_) {
      return;
    }
    Candidate c;
    if (!pop_candidate(&c)) {
      return;
    }
    evict_one(c);
  }
}

bool EvictionServer::evict_one(const Candidate& c) {
  PageRef* ref = c.ref.get();
  // Parent/child split dependency: if the parent index changed since the
  // candidate was collected, this ref may already be deleted; skip it.
  if (eng_.root_.version.load(std::memory_order_acquire) != c.parent_version) {
    return false;
  }
  if (ref->state.load(std::memory_order_acquire) != RefState::kMem) {
    return false;
  }
  // Re-load and hazard-protect the page at eviction time: the candidate was
  // collected earlier and the page may have been swapped since.
  Page* p = ref->page.load(std::memory_order_acquire);
  if (p == nullptr) {
    return false;
  }
  auto guard = eng_.reg_.acquire();
  guard.protect(p);
  if (ref->page.load(std::memory_order_acquire) != p) {
    return false;
  }
  if (p->update_bytes.load(std::memory_order_relaxed) > 0) {
    const ReconcileResult r = reconcile_page(eng_, ref, p, &guard);
    if (r == ReconcileResult::kOkSplit) {
      return true; // children stay in memory; counted as progress
    }
    if (r != ReconcileResult::kOk) {
      return false; // hazard conflict or contention: graceful abort
    }
    p = ref->page.load(std::memory_order_acquire);
    if (p == nullptr) {
      return true;
    }
    guard.protect(p);
    if (ref->page.load(std::memory_order_acquire) != p) {
      return true;
    }
  }
  // Clean-page eviction: claim the ref, re-verify, then detach atomically.
  RefState expected = RefState::kMem;
  if (!ref->state.compare_exchange_strong(expected, RefState::kEvicting,
                                          std::memory_order_acq_rel)) {
    return false;
  }
  if (eng_.reg_.is_hazardous_except(p, guard.slot_index()) ||
      ref->page.load(std::memory_order_acquire) != p) {
    ref->state.store(RefState::kMem, std::memory_order_release);
    eng_.stats_.hazard_aborts.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  // Serialize with in-flight writers: once `reconciling` is set under the
  // page lock, no writer can append to the page anymore. If an update
  // slipped in before we claimed the lock, back off and leave the page
  // resident so its updates are reconciled instead of lost.
  {
    std::lock_guard<std::mutex> lk(p->mod_mtx);
    if (p->reconciling ||
        ref->page.load(std::memory_order_acquire) != p ||
        p->update_bytes.load(std::memory_order_relaxed) != 0) {
      ref->state.store(RefState::kMem, std::memory_order_release);
      return false;
    }
    p->reconciling = true;
  }
  {
    std::lock_guard<std::mutex> lk(ref->load_mtx);
    ref->page.store(nullptr, std::memory_order_release);
    ref->state.store(RefState::kDisk, std::memory_order_release);
  }
  eng_.stats_.mem_bytes.fetch_sub(p->footprint(), std::memory_order_relaxed);
  eng_.stats_.pages_evicted.fetch_add(1, std::memory_order_relaxed);
  // Deferred reclamation: the page is only freed once no hazard pointer in
  // the registry references it.
  eng_.retire(p);
  return true;
}

} // namespace wtx
