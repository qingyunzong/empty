package hql

import (
	"errors"
	"sync"
	"sync/atomic"
	"time"
)

// LeaseClient is the data-plane transport to the control plane. In
// production this is an RPC client; tests use an in-process adapter.
type LeaseClient interface {
	Grant(req GrantRequest) (*Lease, float64, time.Duration, error)
	Return(lease *Lease) (float64, error)
	Recycle(lease *Lease) (float64, error)
}

// DataPlaneConfig tunes adaptive local caching.
type DataPlaneConfig struct {
	NodeID string
	Clock  Clock
	// LeaseTTL is the requested lease duration on every grant.
	LeaseTTL time.Duration
	// CoverWindow is how far ahead each batch should cover at the EWMA
	// consumption rate; it typically equals several control-plane RTTs.
	CoverWindow time.Duration
	// InitialRTT is the assumed control-plane RTT before measurements.
	InitialRTT time.Duration
	// MinBatch / MaxBatch clamp adaptive batch sizes.
	MinBatch float64
	MaxBatch float64
	// RateAlpha / RTTAlpha are EWMA smoothing factors.
	RateAlpha float64
	RTTAlpha  float64
	// PrefetchAhead triggers a refresh when the current lease would be
	// exhausted within this much time at the current rate.
	PrefetchAhead time.Duration
	// ReturnThreshold: when the local lease is younger than this and more
	// than ReturnFraction of it would remain at expiry, it is returned.
	ReturnThreshold time.Duration
	ReturnFraction  float64
}

func (c *DataPlaneConfig) defaults() {
	if c.Clock == nil {
		c.Clock = SystemClock{}
	}
	if c.LeaseTTL <= 0 {
		c.LeaseTTL = time.Second
	}
	if c.CoverWindow <= 0 {
		c.CoverWindow = 500 * time.Millisecond
	}
	if c.InitialRTT <= 0 {
		c.InitialRTT = 20 * time.Millisecond
	}
	if c.MinBatch <= 0 {
		c.MinBatch = 1
	}
	if c.MaxBatch <= 0 {
		c.MaxBatch = 1e9
	}
	if c.RateAlpha <= 0 || c.RateAlpha > 1 {
		c.RateAlpha = 0.25
	}
	if c.RTTAlpha <= 0 || c.RTTAlpha > 1 {
		c.RTTAlpha = 0.2
	}
	if c.PrefetchAhead <= 0 {
		c.PrefetchAhead = 2 * c.InitialRTT
	}
	if c.ReturnThreshold <= 0 {
		c.ReturnThreshold = c.LeaseTTL / 2
	}
	if c.ReturnFraction <= 0 {
		c.ReturnFraction = 0.7
	}
}

// DataPlane is the embeddable local quota cache for one gateway node.
type DataPlane struct {
	cfg    DataPlaneConfig
	client LeaseClient
	clock  Clock

	mu             sync.Mutex
	current        *Lease
	cachedAt       time.Time
	rate           *RateEstimator
	rtt            *EWMA
	lastObs        time.Time
	windowConsumed float64

	fetchMu     sync.Mutex // collapses concurrent prefetch storms
	prefetching atomic.Bool
	stopOnce    sync.Once
	stopCh      chan struct{}

	allowed          atomic.Uint64 // float64 bits
	rejected         atomic.Uint64
	fetched          atomic.Uint64
	returned         atomic.Uint64
	replaced         atomic.Uint64 // tokens returned when superseding a lease
	replacedConsumed atomic.Uint64 // tokens spent from superseded leases
	expired          atomic.Uint64
	closed           atomic.Bool
}

// NewDataPlane creates a local quota cache for one node.
func NewDataPlane(cfg DataPlaneConfig, client LeaseClient) *DataPlane {
	cfg.defaults()
	return &DataPlane{
		cfg:     cfg,
		client:  client,
		clock:   cfg.Clock,
		rate:    NewRateEstimator(cfg.RateAlpha),
		rtt:     NewEWMA(cfg.RTTAlpha),
		lastObs: cfg.Clock.Now(),
		stopCh:  make(chan struct{}),
	}
}

// Allow tries to consume cost tokens from the local cached lease. It never
// blocks on the control plane: a miss either triggers an asynchronous
// refresh (when a lease still exists) or a synchronous one for the first
// lease. Expired leases are never served.
func (dp *DataPlane) Allow(cost float64) bool {
	if cost <= 0 {
		return true
	}
	if dp.closed.Load() {
		return false
	}
	now := dp.clock.Now()

	dp.mu.Lock()
	lease := dp.current
	dp.mu.Unlock()

	if lease == nil || lease.ExpiredAt(now) {
		if lease != nil {
			dp.retireExpired(lease)
		}
		// First-fill / expired path: synchronously fetch so the node can
		// serve without dropping the request.
		dp.fetchMu.Lock()
		ok := dp.refresh(now)
		dp.fetchMu.Unlock()
		if !ok {
			dp.rejected.Add(1)
			return false
		}
		dp.mu.Lock()
		lease = dp.current
		dp.mu.Unlock()
	} else if lease.Remaining() < cost {
		// Lease alive but too small / nearly empty: refresh async and
		// fail this request fast rather than blocking the hot path.
		dp.triggerPrefetch()
		dp.rejected.Add(1)
		return false
	}

	if lease == nil || lease.ExpiredAt(now) {
		dp.rejected.Add(1)
		return false
	}
	got := lease.Consume(cost)
	if got < cost {
		dp.rejected.Add(1)
		return false
	}
	dp.observe(cost)
	addFloatAtomic(&dp.allowed, cost)
	dp.maybePrefetch(now)
	return true
}

// observe records local consumption into the rate EWMA.
func (dp *DataPlane) observe(tokens float64) {
	dp.mu.Lock()
	defer dp.mu.Unlock()
	dp.windowConsumed += tokens
	now := dp.clock.Now()
	d := now.Sub(dp.lastObs)
	if d >= dp.cfg.CoverWindow/4 {
		dp.rate.Observe(dp.windowConsumed, d)
		dp.windowConsumed = 0
		dp.lastObs = now
	}
}

// maybePrefetch asynchronously refreshes once the cached lease is projected
// to run dry within PrefetchAhead.
func (dp *DataPlane) maybePrefetch(now time.Time) {
	dp.mu.Lock()
	lease := dp.current
	rate := dp.rate.RatePerSecond()
	dp.mu.Unlock()
	if lease == nil {
		return
	}
	remaining := lease.Remaining()
	if rate <= 0 {
		if remaining <= dp.cfg.MinBatch {
			dp.triggerPrefetch()
		}
		return
	}
	timeLeft := time.Duration(remaining / rate * float64(time.Second))
	if timeLeft <= dp.cfg.PrefetchAhead {
		dp.triggerPrefetch()
	}
}

// triggerPrefetch launches at most one background refresh at a time;
// failed or empty rounds clear the flag on completion so the next miss
// can retry instead of piling up goroutines on the hot path.
func (dp *DataPlane) triggerPrefetch() {
	if !dp.prefetching.CompareAndSwap(false, true) {
		return
	}
	go func() {
		defer dp.prefetching.Store(false)
		dp.prefetch()
	}()
}

// Maintain is the deterministic, test-friendly equivalent of the background
// loop: it refreshes when needed and returns whether a fetch happened.
func (dp *DataPlane) Maintain() bool {
	now := dp.clock.Now()
	dp.mu.Lock()
	lease := dp.current
	rate := dp.rate.RatePerSecond()
	dp.mu.Unlock()
	if lease != nil && lease.ExpiredAt(now) {
		dp.retireExpired(lease)
		lease = nil
	}
	if lease == nil {
		return dp.refresh(now)
	}
	remaining := lease.Remaining()
	if rate > 0 {
		timeLeft := time.Duration(remaining / rate * float64(time.Second))
		if timeLeft <= dp.cfg.PrefetchAhead {
			return dp.refresh(now)
		}
	}
	return false
}

// Start launches a background maintenance loop until Close.
func (dp *DataPlane) Start(interval time.Duration) {
	if interval <= 0 {
		interval = 50 * time.Millisecond
	}
	go func() {
		ticker := time.NewTicker(interval)
		defer ticker.Stop()
		for {
			select {
			case <-dp.stopCh:
				return
			case <-ticker.C:
				dp.triggerPrefetch()
			}
		}
	}()
}

// prefetch collapses concurrent refreshes into one in-flight grant.
func (dp *DataPlane) prefetch() {
	if dp.closed.Load() {
		return
	}
	dp.fetchMu.Lock()
	defer dp.fetchMu.Unlock()
	dp.refresh(dp.clock.Now())
}

// refresh performs one adaptive grant round. It returns false when the
// control plane cannot serve any token right now.
func (dp *DataPlane) refresh(now time.Time) bool {
	if dp.closed.Load() {
		return false
	}
	want, ttl := dp.planRequest(now)
	start := now
	lease, granted, _, err := dp.client.Grant(GrantRequest{
		NodeID: dp.cfg.NodeID,
		Want:   want,
		TTL:    ttl,
	})
	elapsed := dp.clock.Now().Sub(start)
	if err != nil || lease == nil || granted <= 0 {
		return false
	}
	if elapsed > 0 {
		dp.rtt.Observe(float64(elapsed))
	}
	dp.install(lease, now)
	addFloatAtomic(&dp.fetched, granted)
	return true
}

// planRequest computes the adaptive batch size and lease duration from the
// EWMA consumption rate and measured control-plane RTT.
func (dp *DataPlane) planRequest(now time.Time) (float64, time.Duration) {
	dp.mu.Lock()
	rate := dp.rate.RatePerSecond()
	dp.mu.Unlock()

	rtt := dp.estimatedRTT()
	cover := dp.cfg.CoverWindow
	if cover < rtt*2 {
		cover = 2 * rtt
	}
	ttl := dp.cfg.LeaseTTL
	if ttl < cover {
		ttl = cover
	}

	var want float64
	if rate > 0 {
		// Cover projected demand over the cover window plus one RTT of
		// in-flight safety margin.
		want = rate * (cover.Seconds() + rtt.Seconds())
	} else {
		want = dp.cfg.MinBatch
	}
	want = clampFloat(want, dp.cfg.MinBatch, dp.cfg.MaxBatch)
	return want, ttl
}

func (dp *DataPlane) estimatedRTT() time.Duration {
	if dp.rtt.Seen() {
		return time.Duration(dp.rtt.Value())
	}
	return dp.cfg.InitialRTT
}

// install swaps in a new lease, returning the previous one when it still
// holds tokens so idle capacity is not stranded.
func (dp *DataPlane) install(lease *Lease, now time.Time) {
	dp.mu.Lock()
	old := dp.current
	dp.current = lease
	dp.cachedAt = now
	dp.mu.Unlock()
	if old != nil && !old.ExpiredAt(now) && old.Remaining() > 0 {
		if n, err := dp.client.Recycle(old); err == nil {
			addFloatAtomic(&dp.replaced, n)
			addFloatAtomic(&dp.replacedConsumed, old.Consumed())
		}
	}
}

// retireExpired drops a lease whose local deadline has passed without
// returning anything: the control plane reaps it at its own deadline.
func (dp *DataPlane) retireExpired(lease *Lease) {
	dp.mu.Lock()
	if dp.current == lease {
		dp.current = nil
	}
	dp.mu.Unlock()
	addFloatAtomic(&dp.expired, lease.Remaining())
}

// ReturnEarly proactively gives back the unused lease on traffic collapse
// or graceful drain. It only returns leases that are young enough and
// mostly unused; ordinary short leases are simply left to expire.
func (dp *DataPlane) ReturnEarly() float64 {
	now := dp.clock.Now()
	dp.mu.Lock()
	lease := dp.current
	age := time.Duration(0)
	if lease != nil {
		age = now.Sub(dp.cachedAt)
	}
	dp.current = nil
	dp.mu.Unlock()
	if lease == nil || lease.ExpiredAt(now) {
		return 0
	}
	fraction := lease.Remaining() / lease.Granted()
	if age > dp.cfg.ReturnThreshold || fraction < dp.cfg.ReturnFraction {
		dp.mu.Lock()
		if dp.current == nil {
			dp.current = lease
		}
		dp.mu.Unlock()
		return 0
	}
	n, err := dp.client.Return(lease)
	if err != nil {
		dp.mu.Lock()
		if dp.current == nil {
			dp.current = lease
		}
		dp.mu.Unlock()
		return 0
	}
	addFloatAtomic(&dp.returned, n)
	return n
}

// Close returns any outstanding lease and stops background work.
func (dp *DataPlane) Close() error {
	var err error
	dp.stopOnce.Do(func() {
		dp.closed.Store(true)
		close(dp.stopCh)
		dp.mu.Lock()
		lease := dp.current
		dp.current = nil
		dp.mu.Unlock()
		if lease != nil {
			if n, e := dp.client.Return(lease); e == nil {
				addFloatAtomic(&dp.returned, n)
			} else if !errors.Is(e, ErrLeaseClosed) {
				err = e
			}
		}
	})
	return err
}

// DPStats is a data-plane accounting snapshot.
type DPStats struct {
	Allowed          float64
	Rejected         uint64
	Fetched          float64
	Returned         float64
	Replaced         float64
	ReplacedConsumed float64
	Expired          float64
	Rate             float64
	RTT              time.Duration
}

// Stats returns the current accounting snapshot.
func (dp *DataPlane) Stats() DPStats {
	dp.mu.Lock()
	rate := dp.rate.RatePerSecond()
	dp.mu.Unlock()
	return DPStats{
		Allowed:          mathFloat(dp.allowed.Load()),
		Rejected:         dp.rejected.Load(),
		Fetched:          mathFloat(dp.fetched.Load()),
		Returned:         mathFloat(dp.returned.Load()),
		Replaced:         mathFloat(dp.replaced.Load()),
		ReplacedConsumed: mathFloat(dp.replacedConsumed.Load()),
		Expired:          mathFloat(dp.expired.Load()),
		Rate:             rate,
		RTT:              dp.estimatedRTT(),
	}
}
