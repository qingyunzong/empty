// Package failover implements the core of an IETF DHCPv4 failover
// (draft-ietf-dhc-failover) "dual active" lease allocation model on top of
// RFC 2131 leases: split free-address pools, MCLT-bounded lead time, BNDUPD
// peer synchronization and the NORMAL / COMMUNICATIONS-INTERRUPTED /
// PARTNER-DOWN / RECOVER / RECOVER-WAIT state machine.
package failover

import (
	"net/netip"
	"sync"
	"time"
)

// Role identifies which side of the failover relationship owns the primary
// slice of a pool. The primary gets the first half of every pool (FREE), the
// secondary keeps the second half as its own FREE slice and acts as BACKUP
// for the primary slice.
type Role uint8

const (
	RolePrimary Role = iota
	RoleSecondary
)

func (r Role) String() string {
	if r == RolePrimary {
		return "primary"
	}
	return "secondary"
}

// LeaseState mirrors the DHCPv4 lease states used by the failover protocol.
type LeaseState uint8

const (
	StateFree LeaseState = iota
	StateAllocated
	StateOffered
	StateExpired
	StateAbandoned
	StateReleased
	StateBackup
)

func (s LeaseState) String() string {
	switch s {
	case StateFree:
		return "FREE"
	case StateAllocated:
		return "ALLOCATED"
	case StateOffered:
		return "OFFERED"
	case StateExpired:
		return "EXPIRED"
	case StateAbandoned:
		return "ABANDONED"
	case StateReleased:
		return "RELEASED"
	case StateBackup:
		return "BACKUP"
	default:
		return "UNKNOWN"
	}
}

// Lease is one address record. All times are absolute, expressed against the
// clock injected into the owning Peer so tests can be fully deterministic.
type Lease struct {
	IP          netip.Addr
	ClientID    string
	HwAddr      string
	State       LeaseState
	Owner       Role
	Subnet      netip.Prefix
	IAStartTime time.Time
	IAExpire    time.Time
	Bound       bool
	UpdatedAt   time.Time
}

// Expired reports whether the lease has passed its IAE expire time. FREE and
// ABANDONED records are never considered merely "expired" by the clock.
func (l *Lease) Expired(now time.Time) bool {
	switch l.State {
	case StateFree, StateAbandoned, StateBackup:
		return false
	}
	return !l.IAExpire.IsZero() && !now.Before(l.IAExpire)
}

// Store is the lease database abstraction required by the failover engine.
// Implementations must be safe for concurrent use. Returned leases must be
// independent copies so callers cannot mutate stored records without Put.
type Store interface {
	Get(ip netip.Addr) (Lease, bool)
	Put(lease Lease)
	FindClient(clientID, hwAddr string) (Lease, bool)
	Range(fn func(Lease) bool)
	Len() int
}

// MemoryStore is an in-memory Store used by the embedded control plane and
// tests.
type MemoryStore struct {
	mu     sync.RWMutex
	leases map[netip.Addr]Lease
}

func NewMemoryStore() *MemoryStore {
	return &MemoryStore{leases: make(map[netip.Addr]Lease)}
}

func cloneLease(l Lease) Lease { return l }

func (s *MemoryStore) Get(ip netip.Addr) (Lease, bool) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	l, ok := s.leases[ip]
	return cloneLease(l), ok
}

func (s *MemoryStore) Put(lease Lease) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.leases[lease.IP] = cloneLease(lease)
}

func (s *MemoryStore) FindClient(clientID, hwAddr string) (Lease, bool) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	for _, l := range s.leases {
		if l.State == StateFree || l.State == StateBackup || l.State == StateAbandoned {
			continue
		}
		if clientID != "" && l.ClientID == clientID {
			return cloneLease(l), true
		}
		if clientID == "" && l.HwAddr != "" && l.HwAddr == hwAddr {
			return cloneLease(l), true
		}
	}
	return Lease{}, false
}

func (s *MemoryStore) Range(fn func(Lease) bool) {
	s.mu.RLock()
	snapshot := make([]Lease, 0, len(s.leases))
	for _, l := range s.leases {
		snapshot = append(snapshot, cloneLease(l))
	}
	s.mu.RUnlock()
	for _, l := range snapshot {
		if !fn(l) {
			return
		}
	}
}

func (s *MemoryStore) Len() int {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return len(s.leases)
}

// SplitPool deterministically partitions the inclusive address range into a
// primary-owned FREE slice and a secondary-owned FREE slice. Addresses that
// this role does not own are still inserted, marked BACKUP, so the local
// database always knows the full pool and can take over after PARTNER-DOWN.
func SplitPool(store Store, subnet netip.Prefix, start, end netip.Addr, local Role, now time.Time) {
	total := countRange(start, end)
	primaryCount := total / 2
	idx := 0
	for ip := start; ; ip = NextAddr(ip) {
		owner := RoleSecondary
		state := StateBackup
		if idx < primaryCount {
			owner = RolePrimary
		}
		if owner == local {
			state = StateFree
		}
		store.Put(Lease{
			IP:        ip,
			State:     state,
			Owner:     owner,
			Subnet:    subnet,
			UpdatedAt: now,
		})
		if ip == end {
			break
		}
		idx++
	}
}

func countRange(start, end netip.Addr) int {
	count := 1
	for ip := start; ip != end; ip = NextAddr(ip) {
		count++
	}
	return count
}

// NextAddr returns the following IPv4 address.
func NextAddr(ip netip.Addr) netip.Addr {
	b := ip.As4()
	for i := len(b) - 1; i >= 0; i-- {
		b[i]++
		if b[i] != 0 {
			break
		}
	}
	return netip.AddrFrom4(b)
}

// Clock allows deterministic time injection.
type Clock interface {
	Now() time.Time
}

type wallClock struct{}

func (wallClock) Now() time.Time { return time.Now() }

// ManualClock is a controllable Clock for tests.
type ManualClock struct {
	mu  sync.RWMutex
	now time.Time
}

func NewManualClock(start time.Time) *ManualClock {
	return &ManualClock{now: start}
}

func (c *ManualClock) Now() time.Time {
	c.mu.RLock()
	defer c.mu.RUnlock()
	return c.now
}

func (c *ManualClock) Advance(d time.Duration) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.now = c.now.Add(d)
}

func (c *ManualClock) Set(t time.Time) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.now = t
}
