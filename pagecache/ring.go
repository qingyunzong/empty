package pagecache

import (
	"container/list"
	"sync/atomic"
)

// ringElement aliases the container/list element stored on each Page so the
// FIFO ring needs no side table.
type ringElement = list.Element

// pageRing is a FIFO list of resident pages inside one shard. Eviction scans
// from the oldest resident page and skips pinned (refs != 0) and dirty
// pages, so a page in use by a worker or awaiting flush is never removed.
type pageRing struct {
	ll   *list.List
	hand *list.Element
}

func newPageRing() pageRing {
	return pageRing{ll: list.New()}
}

func (r *pageRing) pushBack(p *Page) {
	p.elem = r.ll.PushBack(p)
}

func (r *pageRing) remove(elem *list.Element) {
	if r.hand == elem {
		r.hand = elem.Next()
		if r.hand == nil {
			r.hand = r.ll.Front()
		}
	}
	r.ll.Remove(elem)
}

// evictOne makes at most one full FIFO sweep and returns an evictable page,
// or nil when every resident page is pinned or dirty. The returned page has
// already been unlinked from the ring; the caller removes it from the shard
// map while holding the shard lock.
func (r *pageRing) evictOne() *Page {
	n := r.ll.Len()
	if n == 0 {
		return nil
	}
	if r.hand == nil {
		r.hand = r.ll.Front()
	}
	for i := 0; i < n; i++ {
		elem := r.hand
		next := elem.Next()
		if next == nil {
			next = r.ll.Front()
		}
		p := elem.Value.(*Page)
		if atomic.LoadInt32(&p.refs) == 0 && !p.dirty.Load() {
			r.remove(elem)
			return p
		}
		r.hand = next
	}
	return nil
}

// evictIfNeeded enforces the per-shard capacity budget. Over-capacity is
// tolerated when nothing is currently evictable (all pages pinned/dirty).
func (c *Cache) evictIfNeeded(sh *shard) {
	// During recovery the cache is assembling placeholder pages and must
	// not evict them; capacity enforcement starts once Open finishes.
	if c.stopFlusher == nil {
		return
	}
	for len(sh.pages) >= c.perShard {
		victim := sh.ring.evictOne()
		if victim == nil {
			return
		}
		delete(sh.pages, victim.id)
		c.evictions.Add(1)
	}
}
