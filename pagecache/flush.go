package pagecache

import (
	"sync"
	"time"
)

const flushWakeInterval = time.Millisecond

// flushQueue is the global ordering point for data-file writes. Pages are
// popped in ascending dirtySeq, i.e. the order in which they first became
// dirty, which matches the order their WAL records were appended. A single
// flusher drains it, so data-file writes can never overtake the log order.
type flushQueue struct {
	mu   sync.Mutex
	heap []*Page
	wake chan struct{}
}

func newFlushQueue() *flushQueue {
	return &flushQueue{wake: make(chan struct{}, 1)}
}

// enqueue marks p for flushing. A page already queued is not inserted twice.
func (q *flushQueue) enqueue(p *Page) {
	q.mu.Lock()
	if p.queued {
		q.mu.Unlock()
		return
	}
	p.queued = true
	q.heap = append(q.heap, p)
	q.siftUp(len(q.heap) - 1)
	q.mu.Unlock()
	q.kick()
}

// kick nudges the flusher; a full channel just means a wake is pending.
func (q *flushQueue) kick() {
	select {
	case q.wake <- struct{}{}:
	default:
	}
}

func (q *flushQueue) pop() *Page {
	q.mu.Lock()
	defer q.mu.Unlock()
	if len(q.heap) == 0 {
		return nil
	}
	top := q.heap[0]
	last := len(q.heap) - 1
	q.heap[0] = q.heap[last]
	q.heap[last] = nil
	q.heap = q.heap[:last]
	if len(q.heap) > 0 {
		q.siftDown(0)
	}
	return top
}

func (q *flushQueue) len() int {
	q.mu.Lock()
	n := len(q.heap)
	q.mu.Unlock()
	return n
}

func (q *flushQueue) less(a, b *Page) bool {
	return a.dirtySeq.Load() < b.dirtySeq.Load()
}

func (q *flushQueue) siftUp(i int) {
	for i > 0 {
		parent := (i - 1) / 2
		if !q.less(q.heap[i], q.heap[parent]) {
			return
		}
		q.heap[i], q.heap[parent] = q.heap[parent], q.heap[i]
		i = parent
	}
}

func (q *flushQueue) siftDown(i int) {
	n := len(q.heap)
	for {
		left := 2*i + 1
		if left >= n {
			return
		}
		smallest := left
		if right := left + 1; right < n && q.less(q.heap[right], q.heap[left]) {
			smallest = right
		}
		if !q.less(q.heap[smallest], q.heap[i]) {
			return
		}
		q.heap[i], q.heap[smallest] = q.heap[smallest], q.heap[i]
		i = smallest
	}
}

// flusher runs the single data-file writer. Batching amortizes the fsync
// cost while preserving order: the entire batch is written in heap order
// before one fsync, and durableLSN advances only to the batch minimum.
func (c *Cache) flusher() {
	defer close(c.doneFlusher)
	for {
		select {
		case <-c.stopFlusher:
			c.drainFlush()
			return
		case <-c.fq.wake:
			c.drainFlush()
		case <-time.After(flushWakeInterval):
			c.drainFlush()
		}
	}
}

func (c *Cache) drainFlush() {
	for {
		if err := c.fatalErr(); err != nil {
			return
		}
		batch := make([]*Page, 0, flushBatchMax)
		for len(batch) < flushBatchMax {
			p := c.fq.pop()
			if p == nil {
				break
			}
			batch = append(batch, p)
		}
		if len(batch) == 0 {
			return
		}
		c.flushBatch(batch)
	}
}

// snapshot holds a point-in-time copy of one page made while holding only
// that page's own lock; all disk I/O happens lock-free afterward.
type pageSnapshot struct {
	page *Page
	data []byte
	lsn  uint64
}

func (c *Cache) flushBatch(batch []*Page) {
	snaps := make([]pageSnapshot, 0, len(batch))

	// Snapshot in global dirty order before touching the disk.
	for _, p := range batch {
		p.mu.Lock()
		snap := pageSnapshot{page: p, data: append(make([]byte, 0, c.pageSize), p.data...), lsn: p.lsn}
		snaps = append(snaps, snap)
		p.mu.Unlock()
	}
	c.fq.clearQueued(batch)

	if err := c.ds.writePages(snaps); err != nil {
		// Requeue everything; nothing is marked clean, nothing advances.
		for _, s := range snaps {
			c.fq.enqueue(s.page)
		}
		c.markFatal(err)
		return
	}

	// Pages are on disk; fsync before publishing durability or clearing
	// dirty bits, otherwise a crash could lose updates already evicted.
	if err := c.ds.sync(); err != nil {
		for _, s := range snaps {
			c.fq.enqueue(s.page)
		}
		c.markFatal(err)
		return
	}

	maxLSN := uint64(0)
	for _, s := range snaps {
		p := s.page
		// Hold the page lock and the queue leaf lock together here so an
		// Update cannot observe queued=false and skip re-enqueue between
		// clearing the state and finishing this flush.
		p.mu.Lock()
		c.fq.mu.Lock()
		if p.lsn == s.lsn {
			p.dirty.Store(false)
		} else if !p.queued {
			p.queued = true
			c.fq.heap = append(c.fq.heap, p)
			c.fq.siftUp(len(c.fq.heap) - 1)
		}
		c.fq.mu.Unlock()
		p.mu.Unlock()
		if s.lsn > maxLSN {
			maxLSN = s.lsn
		}
	}
	c.advanceDurable(maxLSN)
	c.fq.kick()

	if c.autoCheckpoint > 0 && c.framesCount.Load() >= int64(c.autoCheckpoint) {
		if err := c.wal.checkpoint(); err == nil {
			c.framesCount.Store(0)
		} else {
			c.markFatal(err)
		}
	}
}

// clearQueued marks the popped batch as no longer queued under the queue
// lock, which is the sole owner of Page.queued.
func (q *flushQueue) clearQueued(batch []*Page) {
	q.mu.Lock()
	for _, p := range batch {
		p.queued = false
	}
	q.mu.Unlock()
}

func (c *Cache) advanceDurable(target uint64) {
	for {
		cur := c.durableLSN.Load()
		if cur >= target || c.durableLSN.CompareAndSwap(cur, target) {
			return
		}
	}
}
