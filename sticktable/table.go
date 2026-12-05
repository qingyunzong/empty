package sticktable

import (
	"container/list"
	"errors"
	"fmt"
	"sync"
	"time"
)

// Config configures a Table.
type Config struct {
	// NodeID is the local node identity used for the local write shard.
	NodeID NodeID
	// Capacity bounds the number of stored entries (LRU eviction). Zero means
	// a default of 1024.
	Capacity int
	// RatePeriods declares the http_req_rate windows tracked per entry.
	RatePeriods []time.Duration
	// DefaultTTL is applied to entries written without an explicit TTL.
	DefaultTTL time.Duration
	// Clock allows injecting a mock clock; defaults to the system clock.
	Clock Clock
}

// ErrUnknownPeriod is returned when an operation references a period that was
// not declared in Config.RatePeriods.
var ErrUnknownPeriod = errors.New("sticktable: rate period not configured")

// EntryView is an aggregated, read-only projection of one stick-table entry.
type EntryView struct {
	Key          Key
	GPC0         int64
	ConnCur      int64
	ServerID     string
	ServerNode   NodeID
	ServerTick   int64
	Rates        map[time.Duration]float64
	ExpireTickMs int64
	ShardCount   int
}

// entry is the stored value; one entry per key holds one shard per source.
type entry struct {
	key     Key
	shards  map[NodeID]*Shard
	lruElem *list.Element
}

// Table is a concurrency-safe bounded LRU stick-table.
type Table struct {
	nodeID   NodeID
	capacity int
	periods  []time.Duration
	ttl      time.Duration
	clock    Clock

	mu  sync.Mutex
	tbl map[Key]*entry
	lru *list.List // front = most recently used

	// OnEvict, when set, is invoked outside the table lock for every key
	// removed by LRU pressure, so callers can replicate the removal.
	OnEvict func(evicted Key)
}

// New validates cfg and builds a Table.
func New(cfg Config) (*Table, error) {
	if cfg.NodeID == "" {
		return nil, errors.New("sticktable: NodeID is required")
	}
	capacity := cfg.Capacity
	if capacity <= 0 {
		capacity = 1024
	}
	clock := cfg.Clock
	if clock == nil {
		clock = SystemClock{}
	}
	periods := append([]time.Duration(nil), cfg.RatePeriods...)
	for _, p := range periods {
		if p <= 0 {
			return nil, fmt.Errorf("sticktable: rate period must be positive, got %s", p)
		}
	}
	return &Table{
		nodeID:   cfg.NodeID,
		capacity: capacity,
		periods:  periods,
		ttl:      cfg.DefaultTTL,
		clock:    clock,
		tbl:      make(map[Key]*entry),
		lru:      list.New(),
	}, nil
}

// Periods reports the configured rate periods.
func (t *Table) Periods() []time.Duration { return append([]time.Duration(nil), t.periods...) }

// NodeID reports the local node identity.
func (t *Table) NodeID() NodeID { return t.nodeID }

// Len reports the number of live entries.
func (t *Table) Len() int {
	t.mu.Lock()
	defer t.mu.Unlock()
	return len(t.tbl)
}

func (t *Table) nowMs() int64 { return t.clock.Now().UnixMilli() }

func (t *Table) ttlDeadline(nowMs int64) int64 {
	if t.ttl <= 0 {
		return 0
	}
	return nowMs + t.ttl.Milliseconds()
}

// local returns the local shard for an entry, creating it if needed. The
// caller must hold t.mu.
func (t *Table) local(e *entry, nowMs int64) *Shard {
	if sh, ok := e.shards[t.nodeID]; ok {
		return sh
	}
	sh := &Shard{
		K:            e.key,
		Source:       t.nodeID,
		ExpireTickMs: t.ttlDeadline(nowMs),
		Rates:        make(map[time.Duration]FreqCtr, len(t.periods)),
	}
	for _, p := range t.periods {
		sh.Rates[p] = newFreqCtr(p, nowMs)
	}
	e.shards[t.nodeID] = sh
	return sh
}

// getOrCreate loads or creates an entry at the MRU position. Caller holds mu.
func (t *Table) getOrCreate(k Key, nowMs int64) *entry {
	e, ok := t.tbl[k]
	if !ok {
		e = &entry{key: k, shards: make(map[NodeID]*Shard)}
		t.tbl[k] = e
		e.lruElem = t.lru.PushFront(e)
	} else {
		t.lru.MoveToFront(e.lruElem)
	}
	return e
}

// evictIfNeeded removes LRU entries while over capacity. Caller holds mu.
func (t *Table) evictIfNeeded() []Key {
	var evicted []Key
	for len(t.tbl) > t.capacity {
		elem := t.lru.Back()
		if elem == nil {
			break
		}
		victim := elem.Value.(*entry)
		t.lru.Remove(elem)
		delete(t.tbl, victim.key)
		evicted = append(evicted, victim.key)
	}
	return evicted
}

// mutate runs fn against the local shard of k, bumps its version and refreshes
// the TTL. Keys evicted by capacity pressure are returned for replication.
func (t *Table) mutate(k Key, fn func(sh *Shard, nowMs int64)) (Shard, []Key, error) {
	if !k.Valid() {
		return Shard{}, nil, errors.New("sticktable: invalid key")
	}
	t.mu.Lock()
	nowMs := t.nowMs()
	e := t.getOrCreate(k, nowMs)
	sh := t.local(e, nowMs)
	fn(sh, nowMs)
	sh.Version++
	if t.ttl > 0 {
		sh.ExpireTickMs = t.ttlDeadline(nowMs)
	}
	evicted := t.evictIfNeeded()
	snapshot := sh.clone()
	t.mu.Unlock()

	if t.OnEvict != nil {
		for _, key := range evicted {
			t.OnEvict(key)
		}
	}
	return snapshot, evicted, nil
}

// IncrGPC adds delta to the local gpc0 counter (delta may be negative).
func (t *Table) IncrGPC(k Key, delta int64) (Shard, []Key, error) {
	return t.mutate(k, func(sh *Shard, _ int64) { sh.GPC0 += delta })
}

// SetConn records the locally observed current connection count.
func (t *Table) SetConn(k Key, conn int64) (Shard, []Key, error) {
	return t.mutate(k, func(sh *Shard, nowMs int64) {
		sh.ConnCur = conn
		sh.ConnTickMs = nowMs
	})
}

// SetServer binds k to a backend server ID (LWW property).
func (t *Table) SetServer(k Key, serverID string) (Shard, []Key, error) {
	return t.mutate(k, func(sh *Shard, nowMs int64) {
		sh.ServerID = serverID
		sh.ServerTick = nowMs
	})
}

// ObserveHTTP accounts for one HTTP request, updating every configured rate
// window for k.
func (t *Table) ObserveHTTP(k Key) (Shard, []Key, error) {
	now := t.clock.Now()
	return t.mutate(k, func(sh *Shard, _ int64) {
		for period, ctr := range sh.Rates {
			c := ctr
			c.observe(now)
			sh.Rates[period] = c
		}
	})
}

// Touch refreshes the TTL of k without changing metric columns.
func (t *Table) Touch(k Key) (Shard, []Key, error) {
	return t.mutate(k, func(_ *Shard, _ int64) {})
}
