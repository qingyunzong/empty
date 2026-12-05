#include "hot/hot_page.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace hot {

namespace {

PageHeaderData* Hdr(std::uint8_t* page) {
  return reinterpret_cast<PageHeaderData*>(page);
}

const PageHeaderData* Hdr(const std::uint8_t* page) {
  return reinterpret_cast<const PageHeaderData*>(page);
}

bool VisibleTo(const TupleHeader& t, const Snapshot& snap) {
  if (t.xmin >= snap.xmax) return false;              // inserted after snapshot
  if (t.xmax != 0 && t.xmax < snap.xmax) return false; // deleted before snapshot
  return true;
}

bool DeadToAll(const TupleHeader& t, TransactionId oldest_xmin) {
  return t.xmax != 0 && t.xmax < oldest_xmin;
}

} // namespace

void HotPage::Init(std::uint8_t* page) {
  std::memset(page, 0, kPageSize);
  PageHeaderData* h = Hdr(page);
  h->pd_lower = static_cast<std::uint16_t>(sizeof(PageHeaderData));
  h->pd_upper = static_cast<std::uint16_t>(kPageSize);
  h->pd_maxoff = 0;
}

std::uint16_t HotPage::free_space() const {
  const PageHeaderData* h = Hdr(static_cast<const std::uint8_t*>(page_));
  return static_cast<std::uint16_t>(h->pd_upper - h->pd_lower);
}

OffsetNumber HotPage::max_offset() const {
  return Hdr(static_cast<const std::uint8_t*>(page_))->pd_maxoff;
}

ItemIdData* HotPage::ItemId(OffsetNumber off) {
  const HotPage* self = this;
  return const_cast<ItemIdData*>(self->ItemId(off));
}

const ItemIdData* HotPage::ItemId(OffsetNumber off) const {
  const PageHeaderData* h = Hdr(static_cast<const std::uint8_t*>(page_));
  if (off == kInvalidOffset || off > h->pd_maxoff) return nullptr;
  const std::uint8_t* base = page_ + sizeof(PageHeaderData);
  return reinterpret_cast<const ItemIdData*>(
      base + static_cast<std::size_t>(off - 1) * sizeof(ItemIdData));
}

TupleHeader* HotPage::TupleAt(const ItemIdData* id) {
  const HotPage* self = this;
  return const_cast<TupleHeader*>(self->TupleAt(id));
}

const TupleHeader* HotPage::TupleAt(const ItemIdData* id) const {
  return reinterpret_cast<const TupleHeader*>(page_ + id->lp_off);
}

OffsetNumber HotPage::AllocLinePointer() {
  PageHeaderData* h = Hdr(page_);
  for (OffsetNumber i = 1; i <= h->pd_maxoff; ++i) {
    ItemIdData* id = ItemId(i);
    if (id->lp_flags == LP_UNUSED) return i;
  }
  if (free_space() < sizeof(ItemIdData)) return kInvalidOffset;
  h->pd_maxoff = static_cast<std::uint16_t>(h->pd_maxoff + 1);
  h->pd_lower = static_cast<std::uint16_t>(h->pd_lower + sizeof(ItemIdData));
  ItemIdData* id = ItemId(h->pd_maxoff);
  *id = ItemIdData{0, 0, LP_UNUSED, 0};
  return h->pd_maxoff;
}

bool HotPage::AllocTupleSpace(std::uint16_t payload_len, std::uint16_t* off_out) {
  const std::uint32_t need =
      static_cast<std::uint32_t>(sizeof(TupleHeader)) + payload_len;
  if (free_space() < need) return false;
  PageHeaderData* h = Hdr(page_);
  h->pd_upper = static_cast<std::uint16_t>(h->pd_upper - need);
  *off_out = h->pd_upper;
  return true;
}

OffsetNumber HotPage::Insert(const void* payload, std::uint16_t len,
                             TransactionId xmin) {
  const OffsetNumber slot = AllocLinePointer();
  if (slot == kInvalidOffset) return kInvalidOffset;
  std::uint16_t off = 0;
  if (!AllocTupleSpace(len, &off)) return kInvalidOffset; // slot stays LP_UNUSED
  ItemIdData* id = ItemId(slot);
  id->lp_off = off;
  id->lp_len = static_cast<std::uint16_t>(sizeof(TupleHeader) + len);
  id->lp_flags = LP_NORMAL;
  TupleHeader* t = TupleAt(id);
  t->xmin = xmin;
  t->xmax = 0;
  t->ctid_off = slot; // self: latest version
  t->infomask = 0;
  std::memcpy(page_ + off + sizeof(TupleHeader), payload, len);
  return slot;
}

OffsetNumber HotPage::ChainHead(OffsetNumber off) const {
  OffsetNumber cur = off;
  const OffsetNumber limit = Hdr(static_cast<const std::uint8_t*>(page_))->pd_maxoff;
  for (OffsetNumber hops = 0; hops <= limit; ++hops) {
    const ItemIdData* id = ItemId(cur);
    if (id == nullptr || id->lp_flags != LP_NORMAL) return kInvalidOffset;
    const TupleHeader* t = TupleAt(id);
    if (t->ctid_off == cur || t->ctid_off == kInvalidOffset) return cur;
    cur = t->ctid_off;
  }
  return kInvalidOffset; // cycle: chain broken
}

UpdateStatus HotPage::Update(OffsetNumber off, const void* payload,
                             std::uint16_t len, TransactionId xid,
                             bool indexed_columns_changed,
                             OffsetNumber* new_off) {
  const OffsetNumber head = ChainHead(off);
  if (head == kInvalidOffset) return UpdateStatus::kNotFound;
  ItemIdData* old_id = ItemId(head);
  TupleHeader* oldt = TupleAt(old_id);

  if (!indexed_columns_changed) {
    const OffsetNumber slot = AllocLinePointer();
    std::uint16_t toff = 0;
    if (slot != kInvalidOffset && AllocTupleSpace(len, &toff)) {
      oldt->xmax = xid;
      oldt->infomask = static_cast<std::uint16_t>(oldt->infomask | kHeapHotUpdated);
      oldt->ctid_off = slot;
      ItemIdData* nid = ItemId(slot);
      nid->lp_off = toff;
      nid->lp_len = static_cast<std::uint16_t>(sizeof(TupleHeader) + len);
      nid->lp_flags = LP_NORMAL;
      TupleHeader* nt = TupleAt(nid);
      nt->xmin = xid;
      nt->xmax = 0;
      nt->ctid_off = slot;
      nt->infomask = kHeapOnlyTuple;
      std::memcpy(page_ + toff + sizeof(TupleHeader), payload, len);
      if (new_off != nullptr) *new_off = slot;
      return UpdateStatus::kHot;
    }
  }

  // Cross-page fallback: caller must insert the new version elsewhere.
  oldt->xmax = xid;
  oldt->ctid_off = kInvalidOffset;
  if (new_off != nullptr) *new_off = kInvalidOffset;
  return UpdateStatus::kCrossPageNeeded;
}

bool HotPage::Delete(OffsetNumber off, TransactionId xid) {
  const OffsetNumber head = ChainHead(off);
  if (head == kInvalidOffset) return false;
  TupleAt(ItemId(head))->xmax = xid;
  return true;
}

ReadResult HotPage::GetVisible(OffsetNumber root_off, const Snapshot& snap) const {
  ReadResult res;
  const ItemIdData* id = ItemId(root_off);
  if (id == nullptr || id->lp_flags == LP_UNUSED) return res; // kNotFound
  if (id->lp_flags == LP_DEAD) {
    res.status = ReadStatus::kDeadRoot;
    return res;
  }
  OffsetNumber cur = root_off;
  if (id->lp_flags == LP_REDIRECT) {
    cur = id->lp_off; // exactly one hop
    id = ItemId(cur);
    if (id == nullptr || id->lp_flags != LP_NORMAL) {
      res.status = ReadStatus::kChainBroken;
      return res;
    }
  }
  const OffsetNumber limit = Hdr(page_)->pd_maxoff;
  for (OffsetNumber hops = 0; hops <= limit; ++hops) {
    const TupleHeader* t = TupleAt(id);
    if (VisibleTo(*t, snap)) {
      res.status = ReadStatus::kVisible;
      res.header = t;
      res.payload = page_ + id->lp_off + sizeof(TupleHeader);
      res.payload_len = static_cast<std::uint16_t>(id->lp_len - sizeof(TupleHeader));
      res.offset = cur;
      return res;
    }
    const OffsetNumber next = t->ctid_off;
    if (next == cur || next == kInvalidOffset) {
      res.status = ReadStatus::kInvisible; // chain ends (or continues off-page)
      return res;
    }
    id = ItemId(next);
    if (id == nullptr || id->lp_flags != LP_NORMAL) {
      res.status = ReadStatus::kChainBroken;
      return res;
    }
    const TupleHeader* nt = TupleAt(id);
    if ((nt->infomask & kHeapOnlyTuple) == 0) {
      res.status = ReadStatus::kChainBroken; // next version must be heap-only
      return res;
    }
    cur = next;
  }
  res.status = ReadStatus::kChainBroken; // cycle
  return res;
}

PruneReport HotPage::Prune(TransactionId oldest_xmin) {
  PruneReport rep;
  PageHeaderData* h = Hdr(page_);
  for (OffsetNumber off = 1; off <= h->pd_maxoff; ++off) {
    ItemIdData* id = ItemId(off);
    if (id->lp_flags != LP_NORMAL) continue;
    if ((TupleAt(id)->infomask & kHeapOnlyTuple) != 0) continue; // chain member

    // Collect the chain rooted here.
    std::vector<OffsetNumber> chain;
    chain.push_back(off);
    OffsetNumber cur = off;
    while (chain.size() <= h->pd_maxoff) {
      const TupleHeader* ct = TupleAt(ItemId(cur));
      const OffsetNumber next = ct->ctid_off;
      if (next == cur || next == kInvalidOffset) break;
      const ItemIdData* nid = ItemId(next);
      if (nid == nullptr || nid->lp_flags != LP_NORMAL) break; // off-page/broken
      chain.push_back(next);
      cur = next;
    }
    ++rep.chains_scanned;

    // Dead versions form a prefix of the chain (xmax grows along it).
    std::size_t first_live = chain.size();
    for (std::size_t i = 0; i < chain.size(); ++i) {
      if (!DeadToAll(*TupleAt(ItemId(chain[i])), oldest_xmin)) {
        first_live = i;
        break;
      }
    }

    if (first_live == chain.size()) {
      // Whole chain dead: keep the root slot as LP_DEAD so dangling index
      // entries resolve to a tombstone instead of garbage; VACUUM releases it.
      id->lp_flags = LP_DEAD;
      id->lp_len = 0;
      ++rep.dead_roots;
      for (std::size_t i = 1; i < chain.size(); ++i) {
        ItemIdData* mid = ItemId(chain[i]);
        mid->lp_flags = LP_UNUSED;
        mid->lp_len = 0;
        ++rep.line_pointers_recycled;
      }
    } else if (first_live > 0) {
      id->lp_flags = LP_REDIRECT;
      id->lp_off = chain[first_live];
      id->lp_len = 0;
      ++rep.redirects_created;
      for (std::size_t i = 1; i < first_live; ++i) {
        ItemIdData* mid = ItemId(chain[i]);
        mid->lp_flags = LP_UNUSED;
        mid->lp_len = 0;
        ++rep.line_pointers_recycled;
      }
    }
  }

  const std::uint16_t before = free_space();
  Compact();
  rep.bytes_reclaimed = static_cast<std::uint32_t>(free_space() - before);
  return rep;
}

std::uint32_t HotPage::RemoveDeadRoots() {
  PageHeaderData* h = Hdr(page_);
  std::uint32_t removed = 0;
  for (OffsetNumber off = 1; off <= h->pd_maxoff; ++off) {
    ItemIdData* id = ItemId(off);
    if (id->lp_flags == LP_DEAD) {
      id->lp_flags = LP_UNUSED;
      ++removed;
    }
  }
  return removed;
}

void HotPage::Compact() {
  PageHeaderData* h = Hdr(page_);
  std::vector<ItemIdData*> live;
  for (OffsetNumber off = 1; off <= h->pd_maxoff; ++off) {
    ItemIdData* id = ItemId(off);
    if (id->lp_flags == LP_NORMAL && id->lp_len > 0) live.push_back(id);
  }
  std::sort(live.begin(), live.end(),
            [](const ItemIdData* a, const ItemIdData* b) { return a->lp_off < b->lp_off; });

  // Repack through a scratch buffer so overlapping moves cannot clobber
  // not-yet-relocated tuples. OffsetNumbers and lp_len stay untouched.
  std::vector<std::uint8_t> scratch(kPageSize);
  std::uint16_t upper = static_cast<std::uint16_t>(kPageSize);
  for (ItemIdData* id : live) {
    upper = static_cast<std::uint16_t>(upper - id->lp_len);
    std::memcpy(scratch.data() + upper, page_ + id->lp_off, id->lp_len);
    id->lp_off = upper;
  }
  std::memcpy(page_ + upper, scratch.data() + upper, kPageSize - upper);
  std::memset(page_ + h->pd_lower, 0, static_cast<std::size_t>(upper - h->pd_lower));
  h->pd_upper = upper;
}

} // namespace hot
