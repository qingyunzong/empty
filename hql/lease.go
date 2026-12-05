package hql

import (
	"math"
	"sync/atomic"
	"time"
)

// Lease is a batch of tokens granted to one data-plane node for a bounded
// time window. Tokens not consumed before ExpireAt become invalid: the
// data plane must stop serving them and the control plane reclaims them
// into the issuing buckets.
type Lease struct {
	ID       string
	NodeID   string
	IssuedAt time.Time
	ExpireAt time.Time
	// LocalExpireAt is ExpireAt minus the configured clock-skew guard.
	// Data planes must treat the lease as dead at this earlier instant.
	LocalExpireAt time.Time

	granted  float64
	consumed atomic.Uint64 // math.Float64bits of consumed tokens
	returned atomic.Bool
	clock    Clock

	// Charged records the per-node buckets that paid for this lease so
	// returns and expiries can be credited back to the exact same buckets.
	Charged map[string]float64
	// Borrowed records which charged nodes lent tokens to descendants.
	Borrowed map[string]bool
}

func newLease(id, nodeID string, granted float64, issuedAt, expireAt, localExpireAt time.Time, charged map[string]float64, borrowed map[string]bool, clock Clock) *Lease {
	l := &Lease{
		ID:            id,
		NodeID:        nodeID,
		IssuedAt:      issuedAt,
		ExpireAt:      expireAt,
		LocalExpireAt: localExpireAt,
		granted:       granted,
		Charged:       charged,
		Borrowed:      borrowed,
		clock:         clock,
	}
	l.consumed.Store(math.Float64bits(0))
	return l
}

// Granted is the total token count the control plane issued.
func (l *Lease) Granted() float64 { return l.granted }

// Consumed is the amount the data plane has spent locally.
func (l *Lease) Consumed() float64 { return math.Float64frombits(l.consumed.Load()) }

// Remaining is the amount still usable locally.
func (l *Lease) Remaining() float64 {
	r := l.granted - l.Consumed()
	if r < 0 {
		return 0
	}
	return r
}

// Consume atomically spends up to cost tokens from the lease, refusing to
// overdraw. It returns the amount actually consumed.
func (l *Lease) Consume(cost float64) float64 {
	if cost <= 0 {
		return 0
	}
	if l.clock != nil && l.ExpiredAt(l.clock.Now()) {
		return 0
	}
	for {
		old := l.consumed.Load()
		consumed := math.Float64frombits(old)
		available := l.granted - consumed
		if available <= 0 {
			return 0
		}
		got := math.Min(cost, available)
		if l.consumed.CompareAndSwap(old, math.Float64bits(consumed+got)) {
			return got
		}
	}
}

// ExpiredAt reports whether the lease is dead at instant now, using the
// data-plane local deadline (skew guard already applied).
func (l *Lease) ExpiredAt(now time.Time) bool {
	return !now.Before(l.LocalExpireAt)
}

// controlExpiredAt uses the true control-plane expiry without the skew
// guard, which is what the reaper must wait for before reclaiming.
func (l *Lease) controlExpiredAt(now time.Time) bool {
	return !now.Before(l.ExpireAt)
}
