package doublebuf

import (
	"sync"
	"sync/atomic"
)

// buffer is one stage of the alternating pair. A buffer is either active
// (writers append under mu) or sealed (immutable, owned by the flusher).
type buffer struct {
	mu       sync.Mutex
	sealed   bool
	id       uint64
	recs     []Record
	bytes    int64
	firstLSN uint64
}

// batch is the immutable, queueable snapshot of a sealed buffer. Once
// created it is never mutated, so the flusher and any shutdown spill can
// read it without additional locking.
type batch struct {
	id       uint64
	firstLSN uint64
	recs     []Record
	bytes    int64
}

// appendRecord appends to the active buffer and returns the assigned LSN.
// Callers must hold the store switch lock so a seal-and-swap cannot run
// concurrently; the buffer lock still lets lock-free readers observe a
// consistent slice.
func (b *buffer) appendRecord(lsnCounter *atomic.Uint64, key string, val []byte, size int64) uint64 {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.sealed {
		panic("doublebuf: append into sealed buffer")
	}
	lsn := lsnCounter.Add(1)
	if len(b.recs) == 0 {
		b.firstLSN = lsn
	}
	b.recs = append(b.recs, Record{LSN: lsn, Key: key, Val: val})
	b.bytes += size
	return lsn
}

// seal marks the buffer immutable. Returns false if it was already sealed by
// a concurrent threshold check or flush timer.
func (b *buffer) seal() bool {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.sealed || len(b.recs) == 0 {
		return false
	}
	b.sealed = true
	return true
}

// threshold reports whether the active buffer reached a seal boundary.
func (b *buffer) threshold(maxBytes int64, maxRecords int) bool {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.bytes >= maxBytes || len(b.recs) >= maxRecords
}

func (b *buffer) len() int {
	b.mu.Lock()
	defer b.mu.Unlock()
	return len(b.recs)
}
