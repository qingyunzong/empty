#include "wtx/engine.hpp"

#include "wtx/eviction.hpp"
#include "wtx/reconcile.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <thread>

namespace wtx {

namespace {

bool key_in_range(const std::string& key, const std::string& lo,
                  const std::string& hi) {
  return key >= lo && (hi.empty() || key < hi);
}

bool ranges_overlap(const std::string& ref_lo, const std::string& ref_hi,
                    const std::string& lo, const std::string& hi) {
  return (hi.empty() || ref_lo < hi) && (ref_hi.empty() || lo < ref_hi);
}

} // namespace

Engine::Engine(Config cfg) : cfg_(cfg) {
  mem_trigger_ =
      static_cast<std::uint64_t>(cfg_.eviction_trigger * static_cast<double>(cfg_.cache_bytes));
  mem_target_ =
      static_cast<std::uint64_t>(cfg_.eviction_target * static_cast<double>(cfg_.cache_bytes));
  dirty_trigger_bytes_ = static_cast<std::uint64_t>(cfg_.eviction_dirty_trigger *
                                                    static_cast<double>(cfg_.cache_bytes));
  dirty_target_bytes_ = static_cast<std::uint64_t>(cfg_.eviction_dirty_target *
                                                   static_cast<double>(cfg_.cache_bytes));

  auto* idx = new IndexArray;
  auto ref = std::make_shared<PageRef>();
  ref->lo = "";
  ref->hi = "";
  auto* p = new Page;
  p->id = next_page_id_.fetch_add(1, std::memory_order_relaxed);
  ref->page.store(p, std::memory_order_release);
  ref->state.store(RefState::kMem, std::memory_order_release);
  idx->refs.push_back(std::move(ref));
  root_.index.store(idx, std::memory_order_release);
  stats_.mem_bytes.store(p->footprint(), std::memory_order_relaxed);

  server_.reset(new EvictionServer(*this));
}

Engine::~Engine() {
  stop_eviction();
  // Wait for stragglers, then force-reclaim. Precondition: no user threads
  // are accessing the engine anymore.
  for (std::size_t i = 0; i < 100000 && retire_count() > 0; ++i) {
    reclaim();
    std::this_thread::yield();
  }
  {
    std::lock_guard<std::mutex> lk(retire_mtx_);
    for (const RetireEntry& e : retire_) {
      e.deleter(e.ptr);
    }
    retire_.clear();
  }
  IndexArray* idx = root_.index.load(std::memory_order_acquire);
  if (idx != nullptr) {
    for (const auto& ref : idx->refs) {
      delete ref->page.load(std::memory_order_relaxed);
    }
    delete idx;
  }
}

void Engine::start_eviction() { server_->start(); }

void Engine::stop_eviction() { server_->stop(); }

void Engine::settle() {
  server_->drain();
  reclaim();
}

std::size_t Engine::leaf_count() {
  IndexArray* idx = root_.index.load(std::memory_order_acquire);
  return idx != nullptr ? idx->refs.size() : 0;
}

PageRef* Engine::find_leaf(IndexArray* idx, const std::string& key) {
  const auto& v = idx->refs;
  std::size_t lo = 0;
  std::size_t hi = v.size();
  while (lo < hi) {
    const std::size_t mid = lo + (hi - lo) / 2;
    if (v[mid]->lo <= key) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return v[lo - 1].get();
}

Page* Engine::page_in(PageRef* ref) {
  std::lock_guard<std::mutex> lk(ref->load_mtx);
  if (ref->state.load(std::memory_order_acquire) == RefState::kDeleted) {
    return nullptr;
  }
  Page* p = ref->page.load(std::memory_order_acquire);
  if (p != nullptr) {
    return p;
  }
  auto* np = new Page;
  np->id = next_page_id_.fetch_add(1, std::memory_order_relaxed);
  np->lo = ref->lo;
  np->hi = ref->hi;
  const std::uint64_t addr = ref->disk_addr.load(std::memory_order_relaxed);
  if (addr != 0) {
    const std::string blob = disk_.read(addr);
    deserialize_kvs(blob, np->base);
    np->image_bytes = kvs_image_bytes(np->base);
    stats_.disk_reads.fetch_add(1, std::memory_order_relaxed);
  }
  ref->page.store(np, std::memory_order_release);
  ref->state.store(RefState::kMem, std::memory_order_release);
  stats_.mem_bytes.fetch_add(np->footprint(), std::memory_order_relaxed);
  return np;
}

void Engine::touch(Page* p) {
  const std::uint64_t g = stats_.gen.load(std::memory_order_relaxed);
  const std::uint64_t old = p->read_gen.load(std::memory_order_relaxed);
  if (g > old) {
    p->read_gen.store(g, std::memory_order_relaxed);
  }
}

bool Engine::get(const std::string& key, std::string* out) {
  for (;;) {
    auto g1 = reg_.acquire();
    IndexArray* idx = root_.index.load(std::memory_order_acquire);
    g1.protect(idx);
    if (root_.index.load(std::memory_order_acquire) != idx) {
      continue;
    }
    PageRef* ref = find_leaf(idx, key);
    Page* p = ref->page.load(std::memory_order_acquire);
    if (p == nullptr) {
      p = page_in(ref);
    }
    if (p == nullptr) {
      continue; // ref was deleted by a concurrent split; re-descend
    }
    auto g2 = reg_.acquire();
    g2.protect(p);
    if (ref->page.load(std::memory_order_acquire) != p) {
      continue; // swapped or evicted between load and protect; retry
    }
    touch(p);
    for (Update* u = p->updates.load(std::memory_order_acquire); u != nullptr;
         u = u->next) {
      if (u->key == key) {
        if (u->tombstone) {
          return false;
        }
        *out = u->value;
        return true;
      }
    }
    const auto it =
        std::lower_bound(p->base.begin(), p->base.end(), key,
                         [](const std::pair<std::string, std::string>& kv,
                            const std::string& k) { return kv.first < k; });
    if (it != p->base.end() && it->first == key) {
      *out = it->second;
      return true;
    }
    return false;
  }
}

std::vector<std::pair<std::string, std::string>>
Engine::scan(const std::string& lo, const std::string& hi, std::size_t limit) {
  std::map<std::string, std::optional<std::string>> acc;
  for (;;) {
    auto g1 = reg_.acquire();
    IndexArray* idx = root_.index.load(std::memory_order_acquire);
    g1.protect(idx);
    if (root_.index.load(std::memory_order_acquire) != idx) {
      continue;
    }
    bool retry = false;
    for (const auto& rp : idx->refs) {
      PageRef* ref = rp.get();
      if (!ranges_overlap(ref->lo, ref->hi, lo, hi)) {
        continue;
      }
      Page* p = ref->page.load(std::memory_order_acquire);
      if (p == nullptr) {
        p = page_in(ref);
      }
      if (p == nullptr) {
        retry = true;
        break;
      }
      auto g2 = reg_.acquire();
      g2.protect(p);
      if (ref->page.load(std::memory_order_acquire) != p) {
        retry = true;
        break;
      }
      touch(p);
      for (Update* u = p->updates.load(std::memory_order_acquire);
           u != nullptr; u = u->next) {
        if (key_in_range(u->key, lo, hi) && acc.find(u->key) == acc.end()) {
          acc[u->key] = u->tombstone
                            ? std::optional<std::string>()
                            : std::optional<std::string>(u->value);
        }
      }
      for (const auto& kv : p->base) {
        if (key_in_range(kv.first, lo, hi) && acc.find(kv.first) == acc.end()) {
          acc[kv.first] = kv.second;
        }
      }
    }
    if (retry) {
      acc.clear();
      continue;
    }
    break;
  }
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& kv : acc) {
    if (!kv.second.has_value()) {
      continue;
    }
    out.emplace_back(kv.first, *kv.second);
    if (out.size() >= limit) {
      break;
    }
  }
  return out;
}

void Engine::put(const std::string& key, const std::string& value) {
  update(key, value, false);
}

void Engine::remove(const std::string& key) { update(key, "", true); }

void Engine::update(const std::string& key, const std::string& value,
                    bool tombstone) {
  for (;;) {
    auto g1 = reg_.acquire();
    IndexArray* idx = root_.index.load(std::memory_order_acquire);
    g1.protect(idx);
    if (root_.index.load(std::memory_order_acquire) != idx) {
      continue;
    }
    PageRef* ref = find_leaf(idx, key);
    Page* p = ref->page.load(std::memory_order_acquire);
    if (p == nullptr) {
      p = page_in(ref);
    }
    if (p == nullptr) {
      continue;
    }
    auto g2 = reg_.acquire();
    g2.protect(p);
    if (ref->page.load(std::memory_order_acquire) != p) {
      continue;
    }
    {
      std::lock_guard<std::mutex> lk(p->mod_mtx);
      // Re-check under the page lock: reconciliation sets `reconciling`
      // under the same lock before draining the chain, so an update can
      // never be appended to a page that is being replaced.
      if (p->reconciling ||
          ref->page.load(std::memory_order_acquire) != p) {
        continue;
      }
      auto* u = new Update;
      u->key = key;
      u->value = value;
      u->tombstone = tombstone;
      u->next = p->updates.load(std::memory_order_relaxed);
      p->updates.store(u, std::memory_order_release);
      const std::uint64_t sz =
          static_cast<std::uint64_t>(sizeof(Update)) +
          static_cast<std::uint64_t>(key.size() + value.size());
      p->update_bytes.fetch_add(sz, std::memory_order_relaxed);
      p->update_count.fetch_add(1, std::memory_order_relaxed);
      stats_.mem_bytes.fetch_add(sz, std::memory_order_relaxed);
      const std::uint64_t dirty =
          stats_.dirty_bytes.fetch_add(sz, std::memory_order_relaxed) + sz;
      std::uint64_t peak =
          stats_.peak_dirty_bytes.load(std::memory_order_relaxed);
      while (dirty > peak &&
             !stats_.peak_dirty_bytes.compare_exchange_weak(
                 peak, dirty, std::memory_order_relaxed)) {
      }
      stats_.updates.fetch_add(1, std::memory_order_relaxed);
    }
    break;
  }
  maybe_app_evict();
}

void Engine::maybe_app_evict() {
  if (stats_.dirty_bytes.load(std::memory_order_relaxed) >
          dirty_trigger_bytes_ &&
      server_ != nullptr) {
    stats_.app_assists.fetch_add(1, std::memory_order_relaxed);
    server_->assist(cfg_.app_evict_batch);
  }
}

void Engine::reclaim() {
  std::lock_guard<std::mutex> lk(retire_mtx_);
  std::size_t out = 0;
  for (std::size_t i = 0; i < retire_.size(); ++i) {
    if (reg_.is_hazardous(retire_[i].ptr)) {
      retire_[out++] = retire_[i];
    } else {
      retire_[i].deleter(retire_[i].ptr);
    }
  }
  retire_.resize(out);
}

std::size_t Engine::retire_count() {
  std::lock_guard<std::mutex> lk(retire_mtx_);
  return retire_.size();
}

bool Engine::debug_reconcile_leaf(const std::string& key) {
  IndexArray* idx = root_.index.load(std::memory_order_acquire);
  PageRef* ref = find_leaf(idx, key);
  Page* p = ref->page.load(std::memory_order_acquire);
  if (p == nullptr) {
    return false;
  }
  const ReconcileResult r = reconcile_page(*this, ref, p);
  return r == ReconcileResult::kOk || r == ReconcileResult::kOkSplit;
}

Page* Engine::debug_leaf_page(const std::string& key) {
  IndexArray* idx = root_.index.load(std::memory_order_acquire);
  PageRef* ref = find_leaf(idx, key);
  return ref->page.load(std::memory_order_acquire);
}

void Engine::debug_evict_all() { server_->evict_all(); }

} // namespace wtx
