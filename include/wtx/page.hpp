#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace wtx {

// One entry of the in-memory update chain of a page. Nodes are immutable
// once published and owned by the page; they are freed with the page after
// reconciliation has folded them into the clean disk image.
struct Update {
  std::string key;
  std::string value;
  bool tombstone = false;
  Update* next = nullptr;
};

enum class RefState : std::uint8_t {
  kDisk,     // page lives only on disk; page pointer is null
  kMem,      // page is resident
  kEvicting, // an evictor claimed the ref and is detaching the page
  kDeleted,  // ref was replaced by a split; readers must re-descend
};

// A leaf page: a clean base image (sorted key/value pairs read from disk or
// produced by reconciliation) plus a lock-free-visible chain of in-memory
// updates. Appends to the chain happen under mod_mtx; readers traverse the
// chain lock-free while holding a hazard pointer on the page.
struct Page {
  std::uint64_t id = 0;
  std::string lo; // inclusive lower bound, "" = -inf
  std::string hi; // exclusive upper bound, "" = +inf

  std::vector<std::pair<std::string, std::string>> base; // sorted by key
  std::atomic<Update*> updates{nullptr};
  std::atomic<std::uint64_t> update_bytes{0};
  std::atomic<std::uint64_t> update_count{0};
  std::atomic<std::uint64_t> read_gen{0};
  std::uint64_t image_bytes = 0;

  std::mutex mod_mtx;
  bool reconciling = false; // guarded by mod_mtx

  Page() = default;
  Page(const Page&) = delete;
  Page& operator=(const Page&) = delete;
  ~Page() {
    Update* u = updates.load(std::memory_order_relaxed);
    while (u != nullptr) {
      Update* next = u->next;
      delete u;
      u = next;
    }
  }

  std::uint64_t footprint() const {
    return static_cast<std::uint64_t>(sizeof(Page)) + image_bytes +
           update_bytes.load(std::memory_order_relaxed);
  }
};

// Parent index slot. The page pointer and state are atomics so readers can
// descend without locks; ownership of the PageRef itself is shared between
// index array generations via shared_ptr.
struct PageRef {
  std::string lo;
  std::string hi;
  std::atomic<Page*> page{nullptr};
  std::atomic<RefState> state{RefState::kDisk};
  std::atomic<std::uint64_t> disk_addr{0};
  std::mutex load_mtx;
};

// Immutable copy-on-write index array of an internal page. A split publishes
// a new IndexArray and retires the old one through the hazard-protected
// retire list.
struct IndexArray {
  std::vector<std::shared_ptr<PageRef>> refs; // sorted by lo
};

struct InternalPage {
  std::atomic<IndexArray*> index{nullptr};
  std::atomic<std::uint64_t> version{0}; // bumped on every split install
  std::mutex split_mtx;                  // serializes split installs
};

enum class ReconcileResult : std::uint8_t {
  kOk,              // folded into a single clean page
  kOkSplit,         // update chain exceeded page size; page was split
  kAbortedHazard,   // a hazard pointer referenced the page; gave up
  kAbortedLocked,   // page modification lock was contended
  kAbortedState,    // page/ref state changed underneath us
  kAbortedSplitRace // parent index changed while installing the split
};

struct Stats {
  std::atomic<std::uint64_t> mem_bytes{0};
  std::atomic<std::uint64_t> dirty_bytes{0};
  std::atomic<std::uint64_t> peak_dirty_bytes{0};
  std::atomic<std::uint64_t> gen{0};
  std::atomic<std::uint64_t> updates{0};
  std::atomic<std::uint64_t> pages_evicted{0};
  std::atomic<std::uint64_t> pages_reconciled{0};
  std::atomic<std::uint64_t> pages_split{0};
  std::atomic<std::uint64_t> hazard_aborts{0};
  std::atomic<std::uint64_t> app_assists{0};
  std::atomic<std::uint64_t> app_assist_evictions{0};
  std::atomic<std::uint64_t> disk_reads{0};
  std::atomic<std::uint64_t> disk_writes{0};
};

} // namespace wtx
