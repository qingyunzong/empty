package sticktable

import (
	"errors"
	"sort"
	"time"
)

// MergeResult reports the outcome of applying a remote shard.
type MergeResult struct {
	// Applied is false when the shard was stale and ignored.
	Applied bool
	// Evicted holds keys removed by LRU pressure while applying the shard.
	Evicted []Key
}

// MergeShard applies a remote source shard using CRDT semantics. Per-source
// ordering is enforced with Shard.Version; cross-source columns remain
// disjoint shards and are combined only at read time.
func (t *Table) MergeShard(in Shard) (MergeResult, error) {
	if in.Source == "" {
		return MergeResult{}, errors.New("sticktable: shard requires a source node id")
	}
	if !in.K.Valid() {
		return MergeResult{}, errors.New("sticktable: shard requires a valid key")
	}
	t.mu.Lock()
	nowMs := t.nowMs()

	e, exists := t.tbl[in.K]
	if exists {
		if cur, ok := e.shards[in.Source]; ok && cur.Version >= in.Version {
			t.lru.MoveToFront(e.lruElem)
			t.mu.Unlock()
			return MergeResult{Applied: false}, nil
		}
		t.lru.MoveToFront(e.lruElem)
	} else {
		e = t.getOrCreate(in.K, nowMs)
	}

	shard := in.clone()
	if shard.Rates == nil {
		shard.Rates = map[time.Duration]FreqCtr{}
	}
	for _, p := range t.periods {
		if _, ok := shard.Rates[p]; !ok {
			shard.Rates[p] = newFreqCtr(p, nowMs)
		}
	}
	e.shards[in.Source] = &shard
	evicted := t.evictIfNeeded()
	t.mu.Unlock()

	if t.OnEvict != nil {
		for _, key := range evicted {
			t.OnEvict(key)
		}
	}
	return MergeResult{Applied: true, Evicted: evicted}, nil
}

// Delete removes a key entirely (all source shards) and reports existence.
func (t *Table) Delete(k Key) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	e, ok := t.tbl[k]
	if !ok {
		return false
	}
	t.lru.Remove(e.lruElem)
	delete(t.tbl, k)
	return true
}

// DeleteShard removes one source's shard from k. The key is removed once its
// last shard disappears. Used during teaching-snapshot reconciliation for a
// source that deleted a key the learner still holds.
func (t *Table) DeleteShard(k Key, source NodeID) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	e, ok := t.tbl[k]
	if !ok {
		return false
	}
	if _, ok := e.shards[source]; !ok {
		return false
	}
	delete(e.shards, source)
	if len(e.shards) == 0 {
		t.lru.Remove(e.lruElem)
		delete(t.tbl, k)
	}
	return true
}

// DeleteKeys deletes a set of keys, returning the keys that were present.
func (t *Table) DeleteKeys(keys []Key) []Key {
	t.mu.Lock()
	defer t.mu.Unlock()
	var removed []Key
	for _, k := range keys {
		if e, ok := t.tbl[k]; ok {
			t.lru.Remove(e.lruElem)
			delete(t.tbl, k)
			removed = append(removed, k)
		}
	}
	return removed
}

// entryExpired reports whether every shard has passed its TTL.
func entryExpired(e *entry, nowMs int64) bool {
	for _, sh := range e.shards {
		if sh.ExpireTickMs == 0 || sh.ExpireTickMs > nowMs {
			return false
		}
	}
	return true
}

// Sweep removes TTL-expired entries and returns their keys. Expiry is local
// housekeeping: peers expire the same entries independently using stored
// deadlines, so it is not replicated.
func (t *Table) Sweep() []Key {
	t.mu.Lock()
	nowMs := t.nowMs()
	var expired []Key
	for k, e := range t.tbl {
		if entryExpired(e, nowMs) {
			t.lru.Remove(e.lruElem)
			delete(t.tbl, k)
			expired = append(expired, k)
		}
	}
	t.mu.Unlock()
	return expired
}

// Get returns the aggregated read view for k, or nil if absent or expired.
func (t *Table) Get(k Key) *EntryView {
	t.mu.Lock()
	e, ok := t.tbl[k]
	if !ok {
		t.mu.Unlock()
		return nil
	}
	nowMs := t.nowMs()
	if entryExpired(e, nowMs) {
		t.mu.Unlock()
		return nil
	}
	// A successful read marks the entry recently used, standard LRU semantics.
	t.lru.MoveToFront(e.lruElem)
	view := aggregate(e, t.clock.Now())
	t.mu.Unlock()
	return &view
}

// EntrySnapshot is one key's full per-source state used for full teaching.
type EntrySnapshot struct {
	Key    Key
	Shards []Shard
}

// Snapshot returns deep copies of every live entry, ordered by canonical key.
func (t *Table) Snapshot() []EntrySnapshot {
	t.mu.Lock()
	defer t.mu.Unlock()
	keys := make([]Key, 0, len(t.tbl))
	for k := range t.tbl {
		keys = append(keys, k)
	}
	sort.Slice(keys, func(i, j int) bool { return keys[i].String() < keys[j].String() })

	out := make([]EntrySnapshot, 0, len(keys))
	for _, k := range keys {
		e := t.tbl[k]
		shards := make([]Shard, 0, len(e.shards))
		for _, sh := range e.shards {
			shards = append(shards, sh.clone())
		}
		sort.Slice(shards, func(i, j int) bool { return shards[i].Source < shards[j].Source })
		out = append(out, EntrySnapshot{Key: k, Shards: shards})
	}
	return out
}

// Keys returns all live keys in LRU order (MRU first).
func (t *Table) Keys() []Key {
	t.mu.Lock()
	defer t.mu.Unlock()
	keys := make([]Key, 0, len(t.tbl))
	for elem := t.lru.Front(); elem != nil; elem = elem.Next() {
		keys = append(keys, elem.Value.(*entry).key)
	}
	return keys
}

// aggregate combines disjoint per-source shards into one read view.
func aggregate(e *entry, now time.Time) EntryView {
	view := EntryView{
		Key:        e.key,
		ShardCount: len(e.shards),
		Rates:      map[time.Duration]float64{},
	}
	sources := make([]NodeID, 0, len(e.shards))
	for id := range e.shards {
		sources = append(sources, id)
	}
	sort.Slice(sources, func(i, j int) bool { return sources[i] < sources[j] })

	periodSet := map[time.Duration]struct{}{}
	for _, id := range sources {
		sh := e.shards[id]
		view.GPC0 += sh.GPC0
		view.ConnCur += sh.ConnCur
		for p := range sh.Rates {
			periodSet[p] = struct{}{}
		}
		if sh.ExpireTickMs != 0 && (view.ExpireTickMs == 0 || sh.ExpireTickMs > view.ExpireTickMs) {
			view.ExpireTickMs = sh.ExpireTickMs
		}
		// LWW server binding; source ID breaks equal-timestamp ties.
		if sh.ServerID != "" &&
			(sh.ServerTick > view.ServerTick ||
				(sh.ServerTick == view.ServerTick && sh.Source > view.ServerNode)) {
			view.ServerTick = sh.ServerTick
			view.ServerID = sh.ServerID
			view.ServerNode = sh.Source
		}
	}

	periods := make([]time.Duration, 0, len(periodSet))
	for p := range periodSet {
		periods = append(periods, p)
	}
	sort.Slice(periods, func(i, j int) bool { return periods[i] < periods[j] })
	for _, p := range periods {
		var sum FreqCtr
		for _, id := range sources {
			sum = mergeFreqCtr(sum, e.shards[id].rate(p))
		}
		view.Rates[p] = sum.rateAt(now)
	}
	return view
}
