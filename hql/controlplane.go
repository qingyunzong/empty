package hql

import (
	"errors"
	"math"
	"sync"
	"sync/atomic"
	"time"
)

// Common control-plane errors.
var (
	// ErrTryAgain means no tokens are immediately available; the caller
	// should retry after RetryAfter.
	ErrTryAgain = errors.New("hql: quota unavailable, retry later")
	// ErrLeaseUnknown is returned when a lease id is not registered.
	ErrLeaseUnknown = errors.New("hql: unknown lease")
	// ErrLeaseClosed is returned when acting on an already returned or
	// reclaimed lease.
	ErrLeaseClosed = errors.New("hql: lease already closed")
)

// ControlPlaneConfig tunes lease issuance.
type ControlPlaneConfig struct {
	Clock Clock
	// DefaultTTL is used when a grant request does not specify one.
	DefaultTTL time.Duration
	MinTTL     time.Duration
	MaxTTL     time.Duration
	// SkewGuard is subtracted from each lease's local expiry so data
	// planes stop spending before the control plane considers the lease
	// dead, tolerating cross-node clock skew.
	SkewGuard time.Duration
	// MinGrant is the smallest partial grant worth issuing.
	MinGrant float64
}

func (c *ControlPlaneConfig) withDefaults() {
	if c.Clock == nil {
		c.Clock = SystemClock{}
	}
	if c.DefaultTTL <= 0 {
		c.DefaultTTL = time.Second
	}
	if c.MinTTL <= 0 {
		c.MinTTL = 50 * time.Millisecond
	}
	if c.MaxTTL <= 0 {
		c.MaxTTL = 30 * time.Second
	}
	if c.SkewGuard < 0 {
		c.SkewGuard = 0
	}
	if c.MinGrant <= 0 {
		c.MinGrant = 1e-9
	}
}

// GrantRequest is a data-plane lease request.
type GrantRequest struct {
	NodeID string
	Want   float64
	// TTL is the desired lease duration; zero selects DefaultTTL. It is
	// clamped to [MinTTL, MaxTTL].
	TTL time.Duration
}

// ControlPlane issues leases against the hierarchical tree. It is safe for
// concurrent use. Per-bucket mutexes inside the tree keep contention
// proportional to hot nodes rather than global throughput.
type ControlPlane struct {
	cfg   ControlPlaneConfig
	tree  *Tree
	clock Clock

	mu      sync.Mutex
	leases  map[string]*Lease
	idSeq   atomic.Uint64
	stopped atomic.Bool

	reaperOnce sync.Once
	stopCh     chan struct{}

	grantedTotal   atomic.Uint64 // float64 bits
	reclaimedTotal atomic.Uint64 // float64 bits
	returnedTotal  atomic.Uint64 // float64 bits
	recycledTotal  atomic.Uint64 // float64 bits: superseded-lease returns
	clampedTotal   atomic.Uint64 // float64 bits: returns lost to burst clamp
	grantCalls     atomic.Uint64
	deniedCalls    atomic.Uint64
}

// NewControlPlane wraps a Tree with lease issuance.
func NewControlPlane(cfg ControlPlaneConfig, tree *Tree) *ControlPlane {
	cfg.withDefaults()
	return &ControlPlane{
		cfg:    cfg,
		tree:   tree,
		clock:  cfg.Clock,
		leases: make(map[string]*Lease),
		stopCh: make(chan struct{}),
	}
}

// Tree exposes the underlying hierarchy.
func (cp *ControlPlane) Tree() *Tree { return cp.tree }

// Grant issues up to req.Want tokens against the leaf-to-root path. A
// partial grant is returned when only part of the request can be served
// immediately; ErrTryAgain (with a retry delay) is returned when nothing
// is available.
func (cp *ControlPlane) Grant(req GrantRequest) (*Lease, float64, time.Duration, error) {
	if cp.stopped.Load() {
		return nil, 0, 0, errors.New("hql: control plane stopped")
	}
	if req.Want <= 0 {
		return nil, 0, 0, errors.New("hql: grant request must want positive tokens")
	}
	cp.grantCalls.Add(1)

	// First try the full batch: all-or-nothing with internal rollback.
	res, wait, err := cp.tree.Take(req.NodeID, req.Want)
	if err != nil {
		return nil, 0, 0, err
	}
	if res.Granted < req.Want {
		// Compute the largest immediately servable batch and retry.
		partial := cp.tree.MaxHardServable(req.NodeID, req.Want)
		if partial < cp.cfg.MinGrant {
			cp.deniedCalls.Add(1)
			return nil, 0, wait, ErrTryAgain
		}
		res, wait, err = cp.tree.Take(req.NodeID, partial)
		if err != nil {
			return nil, 0, 0, err
		}
		if res.Granted < partial {
			// Lost a race; one more conservative attempt.
			partial = cp.tree.MaxHardServable(req.NodeID, req.Want)
			if partial < cp.cfg.MinGrant {
				cp.deniedCalls.Add(1)
				return nil, 0, wait, ErrTryAgain
			}
			res, _, err = cp.tree.Take(req.NodeID, partial)
			if err != nil {
				return nil, 0, 0, err
			}
			if res.Granted < partial {
				cp.deniedCalls.Add(1)
				return nil, 0, wait, ErrTryAgain
			}
		}
	}

	ttl := req.TTL
	if ttl <= 0 {
		ttl = cp.cfg.DefaultTTL
	}
	if ttl < cp.cfg.MinTTL {
		ttl = cp.cfg.MinTTL
	}
	if ttl > cp.cfg.MaxTTL {
		ttl = cp.cfg.MaxTTL
	}
	now := cp.clock.Now()
	expire := now.Add(ttl)
	localExpire := expire
	if cp.cfg.SkewGuard > 0 {
		localExpire = expire.Add(-cp.cfg.SkewGuard)
		if localExpire.Before(now) {
			localExpire = now
		}
	}

	id := cp.newLeaseID()
	lease := newLease(id, req.NodeID, res.Granted, now, expire, localExpire, res.Charged, res.Borrowed, cp.clock)
	cp.mu.Lock()
	cp.leases[id] = lease
	cp.mu.Unlock()

	addFloatAtomic(&cp.grantedTotal, res.Granted)
	return lease, res.Granted, 0, nil
}

// Return gives back the unused portion of a lease ahead of expiry, used on
// graceful shutdown or sudden traffic drops. It is idempotent.
func (cp *ControlPlane) Return(lease *Lease) (float64, error) {
	return cp.returnLease(lease, false)
}

// Recycle returns a lease that is being immediately superseded by a larger
// one on the same node. The tokens remain in the data plane's working set,
// so they are accounted as recycled rather than returned.
func (cp *ControlPlane) Recycle(lease *Lease) (float64, error) {
	return cp.returnLease(lease, true)
}

func (cp *ControlPlane) returnLease(lease *Lease, recycled bool) (float64, error) {
	if lease == nil {
		return 0, ErrLeaseUnknown
	}
	if !lease.returned.CompareAndSwap(false, true) {
		return 0, ErrLeaseClosed
	}
	remaining := lease.Remaining()
	if remaining > 0 {
		clamped := cp.putWithClamp(lease, remaining)
		if recycled {
			addFloatAtomic(&cp.recycledTotal, remaining)
		} else {
			addFloatAtomic(&cp.returnedTotal, remaining)
		}
		addFloatAtomic(&cp.clampedTotal, clamped)
	}
	cp.mu.Lock()
	delete(cp.leases, lease.ID)
	cp.mu.Unlock()
	return remaining, nil
}

// ReapExpired reclaims every lease whose control-plane deadline has
// passed. It is safe to call directly (deterministic tests) or from the
// background reaper started by StartReaper.
func (cp *ControlPlane) ReapExpired() float64 {
	now := cp.clock.Now()
	var dead []*Lease
	cp.mu.Lock()
	for id, l := range cp.leases {
		if l.controlExpiredAt(now) && l.returned.CompareAndSwap(false, true) {
			dead = append(dead, l)
			delete(cp.leases, id)
		}
	}
	cp.mu.Unlock()

	var reclaimed float64
	for _, l := range dead {
		remaining := l.Remaining()
		if remaining > 0 {
			addFloatAtomic(&cp.clampedTotal, cp.putWithClamp(l, remaining))
			reclaimed += remaining
		}
	}
	if reclaimed > 0 {
		addFloatAtomic(&cp.reclaimedTotal, reclaimed)
	}
	return reclaimed
}

// putWithClamp returns tokens and measures how much was rejected by
// burst clamping (capacity that legitimately cannot be restocked).
func (cp *ControlPlane) putWithClamp(l *Lease, target float64) float64 {
	r := cp.scaleResult(l, target)
	accepted := cp.tree.PutMeasured(r)
	if clamped := target - accepted; clamped > 0 {
		return clamped
	}
	return 0
}

// StartReaper launches a background goroutine that reclaims expired leases
// at the given interval until Close.
func (cp *ControlPlane) StartReaper(interval time.Duration) {
	if interval <= 0 {
		interval = time.Second
	}
	cp.reaperOnce.Do(func() {
		go func() {
			ticker := time.NewTicker(interval)
			defer ticker.Stop()
			for {
				select {
				case <-cp.stopCh:
					return
				case <-ticker.C:
					cp.ReapExpired()
				}
			}
		}()
	})
}

// Close stops the background reaper. Outstanding leases are left to expire
// and be reclaimed on a final explicit ReapExpired call.
func (cp *ControlPlane) Close() {
	if cp.stopped.CompareAndSwap(false, true) {
		close(cp.stopCh)
	}
}

// ReadyAt reports how long until cost tokens can be granted immediately
// along the leaf path. It is the worst wait among the hard nodes.
func (cp *ControlPlane) ReadyAt(leafID string, cost float64) (time.Duration, error) {
	return cp.tree.ReadyAt(leafID, cost)
}

// ActiveLeases returns the number of currently outstanding leases.
func (cp *ControlPlane) ActiveLeases() int {
	cp.mu.Lock()
	defer cp.mu.Unlock()
	return len(cp.leases)
}

// SnapshotLeases copies the currently outstanding leases. Callers own the
// slice; the lease pointers remain live atomic objects.
func (cp *ControlPlane) SnapshotLeases() []*Lease {
	cp.mu.Lock()
	defer cp.mu.Unlock()
	out := make([]*Lease, 0, len(cp.leases))
	for _, l := range cp.leases {
		out = append(out, l)
	}
	return out
}

// CPStats is a control-plane accounting snapshot.
type CPStats struct {
	Granted   float64
	Returned  float64
	Recycled  float64
	Reclaimed float64
	Clamped   float64
	Grants    uint64
	Denied    uint64
	Active    int
}

// Stats returns the current accounting snapshot.
func (cp *ControlPlane) Stats() CPStats {
	cp.mu.Lock()
	active := len(cp.leases)
	cp.mu.Unlock()
	return CPStats{
		Granted:   mathFloat(cp.grantedTotal.Load()),
		Returned:  mathFloat(cp.returnedTotal.Load()),
		Recycled:  mathFloat(cp.recycledTotal.Load()),
		Reclaimed: mathFloat(cp.reclaimedTotal.Load()),
		Clamped:   mathFloat(cp.clampedTotal.Load()),
		Grants:    cp.grantCalls.Load(),
		Denied:    cp.deniedCalls.Load(),
		Active:    active,
	}
}

func (cp *ControlPlane) newLeaseID() string {
	n := cp.idSeq.Add(1)
	return "lease-" + itoa(n)
}

// scaleResult builds a TakeResult that returns target tokens (typically the
// lease remainder) while preserving the per-node charge distribution.
//
// A node can only give back what it actually holds for this lease: when
// the remainder shrinks, each per-node credit is capped at the node's
// original charge and floored at zero. Borrowing already means a leaf
// paid less than the full cost, so a naive proportional scale could
// produce negative credits. Shortfall or excess is redistributed along
// the deterministic leaf-to-root path (root absorbs last when filling,
// root gives back first when shrinking) so per-node returns sum to
// target exactly and do not depend on map iteration order.
func (cp *ControlPlane) scaleResult(l *Lease, target float64) TakeResult {
	ratio := target / l.granted
	charged := make(map[string]float64, len(l.Charged))
	var sum float64
	for id, amount := range l.Charged {
		part := clampFloat(amount*ratio, 0, amount)
		charged[id] = part
		sum += part
	}
	path, err := cp.tree.pathToRoot(l.NodeID)
	if err != nil {
		return TakeResult{LeafID: l.NodeID, Charged: charged, Borrowed: l.Borrowed, Granted: target}
	}
	if sum < target {
		deficit := target - sum
		// Root-last fill: exhaust subtree headroom before global capacity.
		for i := len(path) - 1; i >= 0; i-- {
			id := path[i].cfg.ID
			amount, ok := l.Charged[id]
			if !ok {
				continue
			}
			headroom := amount - charged[id]
			add := math.Min(deficit, headroom)
			if add > 0 {
				charged[id] += add
				sum += add
				deficit -= add
			}
			if deficit <= 1e-12 {
				break
			}
		}
	} else if sum > target {
		excess := sum - target
		// Root-first shrink: global capacity releases before subtrees.
		for _, n := range path {
			id := n.cfg.ID
			remove := math.Min(excess, charged[id])
			if remove > 0 {
				charged[id] -= remove
				sum -= remove
				excess -= remove
			}
			if excess <= 1e-12 {
				break
			}
		}
	}
	return TakeResult{LeafID: l.NodeID, Charged: charged, Borrowed: l.Borrowed, Granted: target}
}

func addFloatAtomic(u *atomic.Uint64, delta float64) {
	for {
		old := u.Load()
		cur := mathFloat(old)
		if u.CompareAndSwap(old, mathBits(cur+delta)) {
			return
		}
	}
}
