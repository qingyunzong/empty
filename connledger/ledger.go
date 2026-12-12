// Package connledger is a crash-safe persistent ledger of per-tenant active
// connections for access-proxy control planes.
//
// The ledger guarantees:
//
//   - Zero-race concurrent Acquire/Release/Kick across goroutines and tenants.
//   - A tenant can never exceed its configured connection limit: the check and
//     the insertion happen atomically under the tenant shard lock.
//   - The active-connection set is the single source of truth; the active
//     counter is always len(set), so it can never drift negative on any
//     restart. Counters are never persisted independently.
//   - Every state change is appended as a checksummed WAL frame; a torn tail
//     from SIGKILL/power loss is detected and truncated on open, and never
//     blocks loading. State conservation holds for every crash point.
//
// State is sharded by tenant into a fixed power-of-two number of shards, each
// with its own append-only WAL segment files and a single mutex, so concurrent
// operations on different tenants never contend.
package connledger

import (
	"errors"
	"fmt"
	"sort"
	"sync"
	"sync/atomic"
)

// Sentinel errors returned by ledger operations.
var (
	// ErrLimitExceeded is returned by Acquire when the tenant is already at
	// its connection limit.
	ErrLimitExceeded = errors.New("connledger: tenant connection limit exceeded")
	// ErrConnExists is returned by Acquire when the connection ID is already
	// active for the tenant, preventing a double increment.
	ErrConnExists = errors.New("connledger: tenant connection already active")
	// ErrClosed is returned after Close.
	ErrClosed = errors.New("connledger: ledger closed")
	// ErrLocked is returned when another process holds the directory lock.
	ErrLocked = errors.New("connledger: directory already locked by another process")
)

// SyncMode controls WAL durability vs. throughput.
type SyncMode int

const (
	// SyncEveryOp fsyncs after every mutation. Strongest durability, slowest.
	SyncEveryOp SyncMode = iota
	// SyncInterval lets a background goroutine fsync dirty shards on a timer
	// (default 10ms). At most one interval of mutations can be lost on an
	// OS-level crash; state conservation always holds.
	SyncInterval
	// SyncNever never fsyncs. Maximum throughput; conservation still holds,
	// the OS page cache determines the recovery point.
	SyncNever
)

const (
	defaultShards       = 64
	defaultSegmentBytes = 32 << 20 // 32 MiB
	defaultCompactBytes = 64 << 20 // 64 MiB
	defaultSyncEveryMS  = 10
)

// Config configures a Ledger. The zero value is valid and means defaults.
type Config struct {
	// Shards is the number of independent tenant shards. Must be a power of
	// two; zero selects 64.
	Shards int
	// SegmentBytes rotates a shard's WAL when its current segment exceeds
	// this size. Zero selects 32 MiB.
	SegmentBytes int64
	// CompactBytes rewrites a shard into a snapshot plus a fresh segment when
	// its WAL grows past this size. Zero selects 64 MiB.
	CompactBytes int64
	// Sync selects the durability strategy. Zero is SyncInterval.
	Sync SyncMode
	// SyncIntervalMS is the fsync period in SyncInterval mode. Zero selects
	// 10ms. Ignored in other modes.
	SyncIntervalMS int
}

func (c Config) withDefaults() (Config, error) {
	if c.Shards == 0 {
		c.Shards = defaultShards
	}
	if c.Shards < 1 || c.Shards&(c.Shards-1) != 0 {
		return c, fmt.Errorf("connledger: Shards must be a power of two, got %d", c.Shards)
	}
	if c.SegmentBytes == 0 {
		c.SegmentBytes = defaultSegmentBytes
	}
	if c.CompactBytes == 0 {
		c.CompactBytes = defaultCompactBytes
	}
	if c.SyncIntervalMS == 0 {
		c.SyncIntervalMS = defaultSyncEveryMS
	}
	if c.CompactBytes < c.SegmentBytes {
		return c, fmt.Errorf("connledger: CompactBytes (%d) must be >= SegmentBytes (%d)", c.CompactBytes, c.SegmentBytes)
	}
	return c, nil
}

// Stats is a point-in-time snapshot of ledger counters.
type Stats struct {
	Tenants     uint64 // number of tenants with any state
	Connections uint64 // total active connections across all tenants
	Rejected    uint64 // Acquire calls rejected by the limit
	Duplicates  uint64 // Acquire calls rejected as duplicate IDs
	Ops         uint64 // total mutating operations applied
	Kicked      uint64 // connections removed by Kick/KickTenant/EnforceLimit
	WalBytes    uint64 // current on-disk WAL size across shards
	Compactions uint64 // number of snapshot compactions completed
}

// TenantInfo describes one tenant's state.
type TenantInfo struct {
	Tenant string
	Limit  uint64 // 0 means unlimited
	Active uint64
}

// Ledger is a persistent, sharded connection ledger. A Ledger is safe for
// concurrent use by many goroutines.
type Ledger struct {
	dir string
	cfg Config

	shards []*shard

	closed atomic.Bool

	flushWg  sync.WaitGroup
	stopFlux chan struct{}

	lockFile *lockedFile
}

// hashShard maps a tenant to a shard with an allocation-free FNV-1a.
func (l *Ledger) hashShard(tenant string) *shard {
	var h uint32 = 2166136261
	for i := 0; i < len(tenant); i++ {
		h ^= uint32(tenant[i])
		h *= 16777619
	}
	return l.shards[int(h&uint32(l.cfg.Shards-1))]
}

// Acquire records a new active connection for tenant. It returns
// ErrLimitExceeded if the tenant is at its limit and ErrConnExists if connID
// is already active.
func (l *Ledger) Acquire(tenant, connID string) error {
	if l.closed.Load() {
		return ErrClosed
	}
	if tenant == "" || connID == "" {
		return errors.New("connledger: tenant and connID must be non-empty")
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()

	t := sh.tenants[tenant]
	if t == nil {
		t = newTenantState()
		sh.tenants[tenant] = t
	}
	if t.limit > 0 && uint64(len(t.conns)) >= t.limit {
		sh.stats.rejected.Add(1)
		return ErrLimitExceeded
	}
	if _, ok := t.conns[connID]; ok {
		sh.stats.duplicates.Add(1)
		return ErrConnExists
	}
	if err := sh.writeConn(opAcquire, tenant, connID); err != nil {
		return err
	}
	t.conns[connID] = struct{}{}
	sh.stats.ops.Add(1)
	return nil
}

// Release removes an active connection. Removing a connection that is not
// active is a no-op (returns nil), so a duplicated release can never drive the
// counter negative.
func (l *Ledger) Release(tenant, connID string) error {
	if l.closed.Load() {
		return ErrClosed
	}
	if tenant == "" || connID == "" {
		return errors.New("connledger: tenant and connID must be non-empty")
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()

	t := sh.tenants[tenant]
	if t == nil {
		return nil
	}
	if _, ok := t.conns[connID]; !ok {
		return nil
	}
	if err := sh.writeConn(opRelease, tenant, connID); err != nil {
		return err
	}
	delete(t.conns, connID)
	sh.stats.ops.Add(1)
	return nil
}

// Kick forcibly removes a connection. Like Release it is idempotent: an
// unknown connection is a no-op.
func (l *Ledger) Kick(tenant, connID string) error {
	if l.closed.Load() {
		return ErrClosed
	}
	if tenant == "" || connID == "" {
		return errors.New("connledger: tenant and connID must be non-empty")
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()

	t := sh.tenants[tenant]
	if t == nil {
		return nil
	}
	if _, ok := t.conns[connID]; !ok {
		return nil
	}
	if err := sh.writeConn(opKick, tenant, connID); err != nil {
		return err
	}
	delete(t.conns, connID)
	sh.stats.ops.Add(1)
	sh.stats.kicked.Add(1)
	return nil
}

// KickTenant forcibly removes every active connection of tenant and returns how
// many were removed. Each eviction is persisted as a kick record.
func (l *Ledger) KickTenant(tenant string) (int, error) {
	if l.closed.Load() {
		return 0, ErrClosed
	}
	if tenant == "" {
		return 0, errors.New("connledger: tenant must be non-empty")
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()

	t := sh.tenants[tenant]
	if t == nil || len(t.conns) == 0 {
		return 0, nil
	}
	n := 0
	for connID := range t.conns {
		if err := sh.writeConn(opKick, tenant, connID); err != nil {
			return n, err
		}
		delete(t.conns, connID)
		n++
	}
	sh.stats.ops.Add(uint64(n))
	sh.stats.kicked.Add(uint64(n))
	return n, nil
}

// EnforceLimit evicts active connections until tenant is at or under its
// configured limit, returning the number evicted. A tenant without a limit is
// never evicted.
func (l *Ledger) EnforceLimit(tenant string) (int, error) {
	if l.closed.Load() {
		return 0, ErrClosed
	}
	if tenant == "" {
		return 0, errors.New("connledger: tenant must be non-empty")
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()

	t := sh.tenants[tenant]
	if t == nil || t.limit == 0 {
		return 0, nil
	}
	n := 0
	for uint64(len(t.conns)) > t.limit {
		var victim string
		for connID := range t.conns {
			victim = connID
			break
		}
		if err := sh.writeConn(opKick, tenant, victim); err != nil {
			return n, err
		}
		delete(t.conns, victim)
		n++
	}
	if n > 0 {
		sh.stats.ops.Add(uint64(n))
		sh.stats.kicked.Add(uint64(n))
	}
	return n, nil
}

// SetLimit sets the maximum number of active connections for tenant. A limit
// of zero means unlimited. Existing connections above a new limit are not
// evicted automatically; call EnforceLimit for that.
func (l *Ledger) SetLimit(tenant string, limit uint64) error {
	if l.closed.Load() {
		return ErrClosed
	}
	if tenant == "" {
		return errors.New("connledger: tenant must be non-empty")
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()

	t := sh.tenants[tenant]
	if t == nil {
		t = newTenantState()
		sh.tenants[tenant] = t
	}
	if err := sh.writeLimit(tenant, limit); err != nil {
		return err
	}
	t.limit = limit
	sh.stats.ops.Add(1)
	return nil
}

// Active returns the number of active connections for tenant.
func (l *Ledger) Active(tenant string) int {
	if l.closed.Load() {
		return 0
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()
	t := sh.tenants[tenant]
	if t == nil {
		return 0
	}
	return len(t.conns)
}

// Limit returns the configured limit for tenant; ok is false if the tenant is
// unknown. A returned limit of zero means unlimited.
func (l *Ledger) Limit(tenant string) (limit uint64, ok bool) {
	if l.closed.Load() {
		return 0, false
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()
	t := sh.tenants[tenant]
	if t == nil {
		return 0, false
	}
	return t.limit, true
}

// Connections returns a sorted snapshot of the active connection IDs for
// tenant.
func (l *Ledger) Connections(tenant string) []string {
	if l.closed.Load() {
		return nil
	}
	sh := l.hashShard(tenant)
	sh.mu.Lock()
	defer sh.mu.Unlock()
	t := sh.tenants[tenant]
	if t == nil {
		return []string{}
	}
	out := make([]string, 0, len(t.conns))
	for connID := range t.conns {
		out = append(out, connID)
	}
	sort.Strings(out)
	return out
}

// Tenants returns information for every known tenant, sorted by tenant name.
func (l *Ledger) Tenants() []TenantInfo {
	var out []TenantInfo
	for _, sh := range l.shards {
		sh.mu.Lock()
		for name, t := range sh.tenants {
			out = append(out, TenantInfo{
				Tenant: name,
				Limit:  t.limit,
				Active: uint64(len(t.conns)),
			})
		}
		sh.mu.Unlock()
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Tenant < out[j].Tenant })
	return out
}

// Stats aggregates counters across all shards.
func (l *Ledger) Stats() Stats {
	var s Stats
	for _, sh := range l.shards {
		sh.mu.Lock()
		s.Tenants += uint64(len(sh.tenants))
		for _, t := range sh.tenants {
			s.Connections += uint64(len(t.conns))
		}
		s.WalBytes += uint64(sh.walBytes)
		sh.mu.Unlock()

		s.Rejected += sh.stats.rejected.Load()
		s.Duplicates += sh.stats.duplicates.Load()
		s.Ops += sh.stats.ops.Load()
		s.Kicked += sh.stats.kicked.Load()
		s.Compactions += sh.stats.compactions.Load()
	}
	return s
}

// Sync flushes every shard's buffered WAL data to stable storage. It is a
// no-op in SyncNever mode.
func (l *Ledger) Sync() error {
	if l.closed.Load() {
		return ErrClosed
	}
	for _, sh := range l.shards {
		if err := sh.sync(); err != nil {
			return err
		}
	}
	return nil
}

// Close flushes all WAL data, stops the background syncer and releases the
// directory lock. It is safe to call multiple times.
func (l *Ledger) Close() error {
	l.closeOnce()
	return nil
}

func (l *Ledger) closeOnce() {
	if !l.closed.CompareAndSwap(false, true) {
		return
	}
	if l.stopFlux != nil {
		close(l.stopFlux)
	}
	l.flushWg.Wait()

	var firstErr error
	for _, sh := range l.shards {
		if err := sh.closeFile(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	if l.lockFile != nil {
		if err := l.lockFile.release(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	_ = firstErr
}
