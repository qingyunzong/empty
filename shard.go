package dedup

import (
	"container/heap"
	"sync"
)

type entry struct {
	key       string
	expiresAt int64
	order     uint64
	index     int
}

type expiryHeap []*entry

func (h expiryHeap) Len() int { return len(h) }

func (h expiryHeap) Less(i, j int) bool {
	if h[i].expiresAt != h[j].expiresAt {
		return h[i].expiresAt < h[j].expiresAt
	}
	return h[i].order < h[j].order
}

func (h expiryHeap) Swap(i, j int) {
	h[i], h[j] = h[j], h[i]
	h[i].index = i
	h[j].index = j
}

func (h *expiryHeap) Push(x any) {
	e := x.(*entry)
	e.index = len(*h)
	*h = append(*h, e)
}

func (h *expiryHeap) Pop() any {
	old := *h
	n := len(old)
	e := old[n-1]
	old[n-1] = nil
	e.index = -1
	*h = old[:n-1]
	return e
}

type shard struct {
	mu        sync.Mutex
	entries   map[string]*entry
	expiry    expiryHeap
	nextOrder uint64
}

func newShard(capacity int) shard {
	return shard{
		entries: make(map[string]*entry, capacity),
		expiry:  make(expiryHeap, 0, capacity),
	}
}

func (s *shard) put(key string, expiresAt int64) {
	if e, ok := s.entries[key]; ok {
		s.update(e, expiresAt)
		return
	}
	s.insert(key, expiresAt)
}

func (s *shard) update(e *entry, expiresAt int64) {
	e.expiresAt = expiresAt
	heap.Fix(&s.expiry, e.index)
}

func (s *shard) insert(key string, expiresAt int64) *entry {
	s.nextOrder++
	e := &entry{key: key, expiresAt: expiresAt, order: s.nextOrder}
	s.entries[key] = e
	heap.Push(&s.expiry, e)
	return e
}

func (s *shard) remove(key string) bool {
	e, ok := s.entries[key]
	if !ok {
		return false
	}
	s.removeEntry(e)
	return true
}

func (s *shard) removeEntry(e *entry) {
	delete(s.entries, e.key)
	heap.Remove(&s.expiry, e.index)
}

func (s *shard) sweep(now int64) int {
	n := 0
	for len(s.expiry) > 0 && s.expiry[0].expiresAt <= now {
		e := heap.Pop(&s.expiry).(*entry)
		delete(s.entries, e.key)
		n++
	}
	return n
}
