package dedup

import (
	"sort"
	"time"
)

// BatchItem is one key/deadline pair for AllowBatch.
type BatchItem struct {
	Key       string
	ExpiresAt time.Time
}

// AllowBytes is Allow for byte-slice keys. The key is copied.
func (l *Ledger) AllowBytes(key []byte, expiresAt time.Time) (bool, error) {
	return l.Allow(string(key), expiresAt)
}

// SeenBytes is Seen for byte-slice keys.
func (l *Ledger) SeenBytes(key []byte) bool { return l.Seen(string(key)) }

// DeleteBytes is Delete for byte-slice keys.
func (l *Ledger) DeleteBytes(key []byte) (bool, error) { return l.Delete(string(key)) }

// AllowTTL records key as allowed for ttl from the configured clock.
func (l *Ledger) AllowTTL(key string, ttl time.Duration) (bool, error) {
	return l.Allow(key, l.now().Add(ttl))
}

// RenewTTL extends a live key by ttl from the configured clock.
func (l *Ledger) RenewTTL(key string, ttl time.Duration) (bool, error) {
	return l.Renew(key, l.now().Add(ttl))
}

// AllowBatch checks and records many keys while sharing one WAL fsync. All
// touched shards are locked in index order, so concurrent single and batch
// callers observe the same exactly-once window semantics.
//
// The returned slice has one entry per input item. Its contents are only
// meaningful when err is nil.
func (l *Ledger) AllowBatch(items []BatchItem) ([]bool, error) {
	return l.AllowBatchAt(items, l.now())
}

// AllowBatchAt is AllowBatch with an explicit current time.
func (l *Ledger) AllowBatchAt(items []BatchItem, now time.Time) ([]bool, error) {
	if len(items) == 0 {
		return []bool{}, nil
	}
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return nil, ErrClosed
	}

	used := make([]bool, len(l.shards))
	capIDs := len(items)
	if capIDs > len(l.shards) {
		capIDs = len(l.shards)
	}
	shardIDs := make([]int, 0, capIDs)
	for i := range items {
		id := l.shardIndex(items[i].Key)
		if !used[id] {
			used[id] = true
			shardIDs = append(shardIDs, id)
		}
	}
	sort.Ints(shardIDs)
	for _, id := range shardIDs {
		l.shards[id].mu.Lock()
	}
	defer func() {
		for i := len(shardIDs) - 1; i >= 0; i-- {
			l.shards[shardIDs[i]].mu.Unlock()
		}
	}()

	nowNs := now.UnixNano()
	results := make([]bool, len(items))
	appended := false
	for i := range items {
		key := items[i].Key
		id := l.shardIndex(key)
		s := &l.shards[id]
		if e, ok := s.entries[key]; ok && e.expiresAt > nowNs {
			l.counts.duplicates.Add(1)
			continue
		}
		exp := deadlineNanos(items[i].ExpiresAt)
		if _, err := l.wal.appendMode(opPut, key, exp, AckBuffered, false); err != nil {
			l.wal.kick()
			return nil, err
		}
		if e, ok := s.entries[key]; ok {
			s.update(e, exp)
		} else {
			s.insert(key, exp)
		}
		results[i] = true
		appended = true
		l.counts.accepted.Add(1)
	}
	if appended && l.opt.Ack != AckBuffered {
		if err := l.wal.sync(); err != nil {
			return nil, err
		}
	} else if appended {
		l.wal.kick()
	}
	return results, nil
}
