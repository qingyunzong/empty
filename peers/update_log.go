package peers

import "sync"

// updateLog is a bounded, append-only log of ordered local updates. Records
// carry contiguous IDs starting at BaseID; older records are discarded once
// every connected peer has acknowledged them.
type updateLog struct {
	mu      sync.Mutex
	nextID  uint64
	baseID  uint64 // ID of records[0]; equals nextID while empty
	records []Record
	limit   int
}

func newUpdateLog(limit int) *updateLog {
	if limit <= 0 {
		limit = 4096
	}
	return &updateLog{nextID: 1, baseID: 1, limit: limit}
}

// append assigns the next monotonic ID and stores a copy of the record.
func (l *updateLog) append(rec Record) Record {
	l.mu.Lock()
	defer l.mu.Unlock()
	rec.ID = l.nextID
	l.nextID++
	l.records = append(l.records, rec)
	if len(l.records) > l.limit {
		drop := len(l.records) - l.limit
		l.records = l.records[drop:]
		l.baseID += uint64(drop)
	}
	return rec
}

// has reports whether ID is still retained in the log.
func (l *updateLog) has(id uint64) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	return id >= l.baseID && id < l.nextID
}

// since returns retained records with ID > after, capped at max entries.
func (l *updateLog) since(after uint64, max int) []Record {
	l.mu.Lock()
	defer l.mu.Unlock()
	if after < l.baseID {
		after = l.baseID - 1
	}
	start := int(after - l.baseID + 1)
	if start < 0 {
		start = 0
	}
	if start > len(l.records) {
		return nil
	}
	end := len(l.records)
	if max > 0 && start+max < end {
		end = start + max
	}
	out := make([]Record, end-start)
	copy(out, l.records[start:end])
	return out
}

// prune discards records whose ID is at or below watermark.
func (l *updateLog) prune(watermark uint64) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if watermark < l.baseID {
		return
	}
	drop := int(watermark - l.baseID + 1)
	if drop > len(l.records) {
		drop = len(l.records)
	}
	l.records = l.records[drop:]
	l.baseID += uint64(drop)
}

// stats returns the next-to-assign ID, the oldest retained ID and the depth.
func (l *updateLog) stats() (nextID, baseID uint64, depth int) {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.nextID, l.baseID, len(l.records)
}
