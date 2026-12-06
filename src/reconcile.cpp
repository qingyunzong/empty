#include "wtx/reconcile.hpp"

#include "wtx/engine.hpp"

#include <map>
#include <optional>

namespace wtx {

namespace {

struct Chunk {
  std::string lo;
  std::string hi;
  KvList kvs;
};

// Greedy packing of the merged key/value list into page-sized chunks. Chunk
// boundaries become the key ranges of the resulting leaf pages.
std::vector<Chunk> chunk_kvs(const KvList& kvs, std::uint64_t page_max,
                             const std::string& lo, const std::string& hi) {
  std::vector<Chunk> chunks;
  std::size_t i = 0;
  for (;;) {
    Chunk c;
    std::uint64_t size = sizeof(std::uint32_t);
    while (i < kvs.size()) {
      const std::uint64_t entry =
          2 * sizeof(std::uint32_t) +
          static_cast<std::uint64_t>(kvs[i].first.size() + kvs[i].second.size());
      if (size + entry > page_max && !c.kvs.empty()) {
        break;
      }
      size += entry;
      c.kvs.push_back(kvs[i]);
      ++i;
    }
    chunks.push_back(std::move(c));
    if (i >= kvs.size()) {
      break;
    }
  }
  for (std::size_t j = 0; j < chunks.size(); ++j) {
    chunks[j].lo = j == 0 ? lo : chunks[j].kvs.front().first;
    chunks[j].hi = j + 1 < chunks.size() ? chunks[j + 1].kvs.front().first : hi;
  }
  return chunks;
}

} // namespace

ReconcileResult reconcile_page(Engine& eng, PageRef* ref, Page* p,
                               const HazardRegistry::Guard* exempt) {
  Stats& st = eng.stats_;
  if (p->update_bytes.load(std::memory_order_relaxed) == 0) {
    return ReconcileResult::kOk; // already clean
  }
  // Graceful abort: never reconcile a page a reader/writer is referencing.
  const std::size_t exempt_slot =
      exempt != nullptr ? exempt->slot_index() : HazardRegistry::kMaxSlots;
  if (eng.reg_.is_hazardous_except(p, exempt_slot)) {
    st.hazard_aborts.fetch_add(1, std::memory_order_relaxed);
    return ReconcileResult::kAbortedHazard;
  }
  {
    std::unique_lock<std::mutex> lk(p->mod_mtx, std::try_to_lock);
    if (!lk.owns_lock()) {
      return ReconcileResult::kAbortedLocked;
    }
    if (p->reconciling ||
        ref->page.load(std::memory_order_acquire) != p) {
      return ReconcileResult::kAbortedState;
    }
    // Blocks further updates to this page; writers retry and land on the
    // replacement page once it is installed.
    p->reconciling = true;
  }

  // The chain is stable now: merge base image + updates (oldest first).
  std::map<std::string, std::optional<std::string>> merged;
  for (const auto& kv : p->base) {
    merged[kv.first] = kv.second;
  }
  std::vector<Update*> chain;
  for (Update* u = p->updates.load(std::memory_order_acquire); u != nullptr;
       u = u->next) {
    chain.push_back(u);
  }
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    const Update* u = *it;
    merged[u->key] = u->tombstone ? std::optional<std::string>()
                                  : std::optional<std::string>(u->value);
  }
  KvList kvs;
  kvs.reserve(merged.size());
  for (const auto& kv : merged) {
    if (kv.second.has_value()) {
      kvs.emplace_back(kv.first, *kv.second);
    }
  }
  const std::uint64_t old_update_bytes =
      p->update_bytes.load(std::memory_order_relaxed);
  std::vector<Chunk> chunks =
      chunk_kvs(kvs, eng.cfg_.page_max_bytes, p->lo, p->hi);

  if (chunks.size() == 1) {
    // Single clean replacement page, atomically swapped into the ref.
    auto* np = new Page;
    np->id = eng.next_page_id_.fetch_add(1, std::memory_order_relaxed);
    np->lo = p->lo;
    np->hi = p->hi;
    np->base = std::move(chunks[0].kvs);
    np->image_bytes = kvs_image_bytes(np->base);
    const std::uint64_t addr = eng.disk_.write(serialize_kvs(np->base));
    st.disk_writes.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> lk(p->mod_mtx);
      ref->disk_addr.store(addr, std::memory_order_relaxed);
      ref->page.store(np, std::memory_order_release);
      ref->state.store(RefState::kMem, std::memory_order_release);
      p->reconciling = false;
    }
    st.mem_bytes.fetch_sub(p->footprint(), std::memory_order_relaxed);
    st.mem_bytes.fetch_add(np->footprint(), std::memory_order_relaxed);
    st.dirty_bytes.fetch_sub(old_update_bytes, std::memory_order_relaxed);
    st.pages_reconciled.fetch_add(1, std::memory_order_relaxed);
    eng.retire(p); // readers may still hold hazard pointers on it
    return ReconcileResult::kOk;
  }

  // Split path: build one page + ref per chunk, then publish a new parent
  // index array atomically.
  std::vector<std::shared_ptr<PageRef>> new_refs;
  std::vector<Page*> new_pages;
  new_refs.reserve(chunks.size());
  new_pages.reserve(chunks.size());
  for (auto& ch : chunks) {
    auto* np = new Page;
    np->id = eng.next_page_id_.fetch_add(1, std::memory_order_relaxed);
    np->lo = ch.lo;
    np->hi = ch.hi;
    np->base = std::move(ch.kvs);
    np->image_bytes = kvs_image_bytes(np->base);
    auto nref = std::make_shared<PageRef>();
    nref->lo = np->lo;
    nref->hi = np->hi;
    nref->disk_addr.store(eng.disk_.write(serialize_kvs(np->base)),
                          std::memory_order_relaxed);
    st.disk_writes.fetch_add(1, std::memory_order_relaxed);
    nref->page.store(np, std::memory_order_release);
    nref->state.store(RefState::kMem, std::memory_order_release);
    new_refs.push_back(std::move(nref));
    new_pages.push_back(np);
  }
  {
    std::lock_guard<std::mutex> split_lk(eng.root_.split_mtx);
    IndexArray* old_idx = eng.root_.index.load(std::memory_order_acquire);
    std::size_t pos = old_idx->refs.size();
    for (std::size_t i = 0; i < old_idx->refs.size(); ++i) {
      if (old_idx->refs[i].get() == ref) {
        pos = i;
        break;
      }
    }
    if (pos == old_idx->refs.size()) {
      // Parent changed underneath us: roll back and leave the page as-is.
      for (Page* np : new_pages) {
        delete np;
      }
      std::lock_guard<std::mutex> lk(p->mod_mtx);
      p->reconciling = false;
      return ReconcileResult::kAbortedSplitRace;
    }
    auto* nidx = new IndexArray;
    nidx->refs.reserve(old_idx->refs.size() - 1 + new_refs.size());
    for (std::size_t i = 0; i < pos; ++i) {
      nidx->refs.push_back(old_idx->refs[i]);
    }
    for (const auto& nr : new_refs) {
      nidx->refs.push_back(nr);
    }
    for (std::size_t i = pos + 1; i < old_idx->refs.size(); ++i) {
      nidx->refs.push_back(old_idx->refs[i]);
    }
    // Atomic publish of the new parent index array.
    eng.root_.index.store(nidx, std::memory_order_release);
    eng.root_.version.fetch_add(1, std::memory_order_acq_rel);
    {
      std::lock_guard<std::mutex> lk(p->mod_mtx);
      // Invalidate the old ref so in-flight writers re-descend instead of
      // appending to the retired page.
      ref->page.store(nullptr, std::memory_order_release);
      ref->state.store(RefState::kDeleted, std::memory_order_release);
      p->reconciling = false;
    }
    st.mem_bytes.fetch_sub(p->footprint(), std::memory_order_relaxed);
    for (const Page* np : new_pages) {
      st.mem_bytes.fetch_add(np->footprint(), std::memory_order_relaxed);
    }
    st.dirty_bytes.fetch_sub(old_update_bytes, std::memory_order_relaxed);
    st.pages_split.fetch_add(1, std::memory_order_relaxed);
    st.pages_reconciled.fetch_add(1, std::memory_order_relaxed);
    eng.retire(old_idx);
    eng.retire(p);
  }
  return ReconcileResult::kOkSplit;
}

} // namespace wtx
