package wtinylfu

import (
	"errors"
	"sync"
	"time"
)

// EvictionReason explains why an entry left the cache.
type EvictionReason uint8

const (
	// EvictedRejected means the candidate lost the TinyLFU frequency duel.
	EvictedRejected EvictionReason = iota
	// EvictedCapacity means the entry was removed to enforce weight capacity.
	EvictedCapacity
	// EvictedExpired means the entry had passed its TTL deadline.
	EvictedExpired
	// EvictedDeleted means the entry was removed by Delete or Resize.
	EvictedDeleted
)

// Stats is a point-in-time snapshot of cache counters.
type Stats struct {
	Hits            int64
	Misses          int64
	Evicted         int64
	EvictedRejected int64
	Expired         int64
	WindowWeight    int64
	ProbationWeight int64
	ProtectedWeight int64
	WindowQuota     int64
	ProbationQuota  int64
	ProtectedQuota  int64
	WindowPercent   float64
}

// Config configures a Cache. Only MaxWeight and Hasher are mandatory.
type Config[K comparable, V any] struct {
	// MaxWeight is the total capacity measured in Weigher units.
	MaxWeight int64
	// Hasher hashes keys; StringHasher/IntegerHasher/ComparableHasher help.
	Hasher func(K) uint64
	// Weigher maps a value to its cost; defaults to constant 1.
	Weigher func(K, V) int64
	// DefaultTTL is applied to Set calls without an explicit TTL;
	// zero disables expiry by default.
	DefaultTTL time.Duration
	// WindowPercent is the initial share (0..1) given to the Window LRU.
	// Zero selects the built-in default of 1%.
	WindowPercent float64
	// ProtectedPercent is the Main share (0..1) given to Protected.
	// Zero selects the built-in default of 80%.
	ProtectedPercent float64
	// SampleSize is the TinyLFU aging period W; zero means 10 * MaxWeight.
	SampleSize int64
	// HillStep is the Window percentage move per adaptation; zero -> 0.002.
	HillStep float64
	// MinWindowPercent / MaxWindowPercent bound the Hill Climber.
	MinWindowPercent float64
	MaxWindowPercent float64
	// JanitorInterval enables a background goroutine that performs expiry
	// sweeps and Hill Climber adaptations. Zero disables it.
	JanitorInterval time.Duration
	// OnEvict, if set, is invoked for every removed entry.
	OnEvict func(key K, value V, reason EvictionReason)
}

// Cache is a concurrent, generic W-TinyLFU cache.
type Cache[K comparable, V any] struct {
	mu sync.Mutex

	items map[K]*node[K, V]

	window    bucket[K, V]
	probation bucket[K, V]
	protected bucket[K, V]

	maxWeight      int64
	windowQuota    int64
	probationQuota int64
	protectedQuota int64

	windowPct  float64
	protectPct float64

	hasher  func(K) uint64
	weigher func(K, V) int64
	ttl     time.Duration
	onEvict func(K, V, EvictionReason)
	sketch  *frequencySketch
	climber *hillClimber

	customSample bool

	hits     int64
	misses   int64
	evicted  int64
	rejected int64
	expired  int64

	janitorStop chan struct{}
	janitorDone chan struct{}
	stopOnce    sync.Once
}

// New constructs a Cache and, when JanitorInterval is positive, starts its
// background maintenance goroutine.
func New[K comparable, V any](cfg Config[K, V]) (*Cache[K, V], error) {
	if cfg.MaxWeight <= 0 {
		return nil, errors.New("wtinylfu: MaxWeight must be positive")
	}
	if cfg.Hasher == nil {
		return nil, errors.New("wtinylfu: Hasher is required")
	}

	weigher := cfg.Weigher
	if weigher == nil {
		weigher = func(K, V) int64 { return 1 }
	}

	windowPct := cfg.WindowPercent
	if windowPct <= 0 {
		windowPct = 0.01
	}
	protectPct := cfg.ProtectedPercent
	if protectPct <= 0 {
		protectPct = protectedRatio()
	}
	if windowPct <= 0 || windowPct >= 1 {
		return nil, errors.New("wtinylfu: WindowPercent must be within (0,1)")
	}
	if protectPct <= 0 || protectPct >= 1 {
		return nil, errors.New("wtinylfu: ProtectedPercent must be within (0,1)")
	}

	minPct := cfg.MinWindowPercent
	if minPct <= 0 {
		minPct = 0.01
	}
	maxPct := cfg.MaxWindowPercent
	if maxPct <= 0 {
		maxPct = 0.5
	}
	if minPct >= maxPct || minPct < 0 || maxPct > 1 {
		return nil, errors.New("wtinylfu: invalid Hill Climber window bounds")
	}

	step := cfg.HillStep
	if step <= 0 {
		step = 0.002
	}

	sampleSize := cfg.SampleSize
	customSample := false
	if sampleSize <= 0 {
		sampleSize = 10 * cfg.MaxWeight
	} else {
		customSample = true
	}

	c := &Cache[K, V]{
		items:        make(map[K]*node[K, V]),
		maxWeight:    cfg.MaxWeight,
		hasher:       cfg.Hasher,
		weigher:      weigher,
		ttl:          cfg.DefaultTTL,
		onEvict:      cfg.OnEvict,
		windowPct:    windowPct,
		protectPct:   protectPct,
		sketch:       newFrequencySketch(cfg.MaxWeight, sampleSize),
		climber:      newHillClimber(windowPct, step, minPct, maxPct),
		customSample: customSample,
	}
	c.window.init()
	c.probation.init()
	c.protected.init()
	c.recomputeQuotas()

	if cfg.JanitorInterval > 0 {
		c.janitorStop = make(chan struct{})
		c.janitorDone = make(chan struct{})
		go c.runJanitor(cfg.JanitorInterval)
	}
	return c, nil
}

func (c *Cache[K, V]) recomputeQuotas() {
	w := int64(float64(c.maxWeight) * c.windowPct)
	if w < 1 {
		w = 1
	}
	if w > c.maxWeight {
		w = c.maxWeight
	}
	main := c.maxWeight - w
	p := int64(float64(main) * c.protectPct)
	c.windowQuota = w
	c.protectedQuota = p
	c.probationQuota = main - p
}

func nowNano() int64 { return time.Now().UnixNano() }

func (c *Cache[K, V]) totalWeightLocked() int64 {
	return c.window.weight + c.probation.weight + c.protected.weight
}

func (c *Cache[K, V]) bucketOf(seg segment) *bucket[K, V] {
	switch seg {
	case segWindow:
		return &c.window
	case segProbation:
		return &c.probation
	default:
		return &c.protected
	}
}

// Get returns the value for key. A miss reports ok == false and still feeds
// the frequency estimator so one-shot scans are remembered only weakly.
func (c *Cache[K, V]) Get(key K) (V, bool) {
	c.mu.Lock()
	defer c.mu.Unlock()

	h := c.hasher(key)
	n, ok := c.items[key]
	if !ok {
		c.misses++
		c.sketch.add(h)
		c.climber.record(segNone, false)
		var zero V
		return zero, false
	}
	if c.isExpired(n, nowNano()) {
		c.removeNode(n, EvictedExpired)
		c.expired++
		c.misses++
		c.sketch.add(h)
		c.climber.record(segNone, false)
		var zero V
		return zero, false
	}

	c.hits++
	c.sketch.add(h)
	c.climber.record(n.seg, true)

	switch n.seg {
	case segWindow:
		c.window.moveFront(n)
	case segProbation:
		c.promote(n)
	case segProtected:
		c.protected.moveFront(n)
	}
	return n.val, true
}

// Set inserts or updates key with the configured default TTL.
func (c *Cache[K, V]) Set(key K, val V) {
	c.SetWithTTL(key, val, c.ttl)
}

// SetWithTTL inserts or updates key with an explicit TTL. A non-positive ttl
// means the entry never expires.
func (c *Cache[K, V]) SetWithTTL(key K, val V, ttl time.Duration) {
	c.mu.Lock()
	defer c.mu.Unlock()

	h := c.hasher(key)
	weight := c.weigher(key, val)
	if weight <= 0 {
		weight = 1
	}
	if weight > c.maxWeight {
		// An entry larger than the whole cache can never be admitted.
		if old, ok := c.items[key]; ok {
			c.removeNode(old, EvictedDeleted)
		}
		c.sketch.add(h)
		return
	}

	var expireAt int64
	if ttl > 0 {
		expireAt = nowNano() + int64(ttl)
	}

	if old, ok := c.items[key]; ok {
		if c.isExpired(old, nowNano()) {
			c.removeNode(old, EvictedExpired)
			c.expired++
		} else {
			c.bucketOf(old.seg).moveFront(old)
			weightDelta := weight - old.weight
			c.bucketOf(old.seg).weight += weightDelta
			old.val = val
			old.expireAt = expireAt
			old.weight = weight
			c.enforceCapacityLocked()
			c.sketch.add(h)
			return
		}
	}

	n := &node[K, V]{
		key:      key,
		val:      val,
		hash:     h,
		weight:   weight,
		expireAt: expireAt,
	}
	c.items[key] = n
	c.window.pushFront(n)
	n.seg = segWindow
	c.sketch.add(h)
	c.enforceCapacityLocked()
}

func (c *Cache[K, V]) isExpired(n *node[K, V], now int64) bool {
	return n.expireAt != 0 && now >= n.expireAt
}

// promote moves a Probation hit into Protected at the MRU front; when the
// Protected segment overflows, its LRU node is demoted to the Probation head
// rather than being evicted outright.
func (c *Cache[K, V]) promote(n *node[K, V]) {
	c.probation.remove(n)
	c.protected.pushFront(n)
	n.seg = segProtected
	if c.protected.weight > c.protectedQuota && c.protectedQuota > 0 {
		victim := c.protected.back()
		if victim != nil {
			c.protected.remove(victim)
			c.probation.pushFront(victim)
			victim.seg = segProbation
		}
	}
}

func (c *Cache[K, V]) removeNode(n *node[K, V], reason EvictionReason) {
	if n.seg != segNone {
		c.bucketOf(n.seg).remove(n)
	}
	delete(c.items, n.key)
	n.seg = segNone
	switch reason {
	case EvictedRejected:
		c.rejected++
		c.evicted++
	case EvictedCapacity:
		c.evicted++
	}
	if c.onEvict != nil {
		c.onEvict(n.key, n.val, reason)
	}
}

// enforceCapacityLocked drives Window overflow into the TinyLFU admission
// duel and then trims the Main segment until total weight fits MaxWeight.
func (c *Cache[K, V]) enforceCapacityLocked() {
	for c.window.weight > c.windowQuota {
		candidate := c.window.back()
		if candidate == nil {
			break
		}
		c.window.remove(candidate)
		candidate.seg = segNone
		c.admitCandidate(candidate)
	}

	for c.totalWeightLocked() > c.maxWeight {
		// Protected overflow demotes first; Probation is the true victim area.
		if c.protected.weight > c.protectedQuota {
			victim := c.protected.back()
			if victim == nil {
				break
			}
			c.protected.remove(victim)
			c.probation.pushFront(victim)
			victim.seg = segProbation
			continue
		}
		victim := c.probation.back()
		if victim == nil {
			victim = c.window.back()
			if victim == nil {
				victim = c.protected.back()
			}
			if victim == nil {
				break
			}
		}
		c.removeNode(victim, EvictedCapacity)
	}
}

// admitCandidate runs the strict TinyLFU frequency duel: the Window evictee
// only enters Main Probation when its estimated frequency is strictly greater
// than that of the Probation LRU victim; ties favor the incumbent victim.
func (c *Cache[K, V]) admitCandidate(candidate *node[K, V]) {
	mainWeight := c.probation.weight + c.protected.weight
	mainQuota := c.probationQuota + c.protectedQuota
	victim := c.probation.back()
	if victim == nil || mainWeight < mainQuota {
		// Main has free capacity: admit without a duel.
		if c.totalWeightLocked() < c.maxWeight {
			c.probation.pushFront(candidate)
			candidate.seg = segProbation
			return
		}
		c.detachCandidate(candidate)
		return
	}

	candFreq := c.sketch.estimate(candidate.hash)
	victimFreq := c.sketch.estimate(victim.hash)
	if candFreq > victimFreq {
		c.removeNode(victim, EvictedRejected)
		c.probation.pushFront(candidate)
		candidate.seg = segProbation
	} else {
		c.detachCandidate(candidate)
	}
}

// detachCandidate drops a Window evictee that has already been unlinked from
// its bucket, so no bucket weight bookkeeping is touched.
func (c *Cache[K, V]) detachCandidate(n *node[K, V]) {
	delete(c.items, n.key)
	n.seg = segNone
	c.rejected++
	c.evicted++
	if c.onEvict != nil {
		c.onEvict(n.key, n.val, EvictedRejected)
	}
}

// Delete removes key from the cache and reports whether it was present.
func (c *Cache[K, V]) Delete(key K) bool {
	c.mu.Lock()
	defer c.mu.Unlock()

	n, ok := c.items[key]
	if !ok {
		return false
	}
	c.removeNode(n, EvictedDeleted)
	return true
}

// Len returns the number of keys currently held.
func (c *Cache[K, V]) Len() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.items)
}

// Weight returns the sum of entry weights currently held.
func (c *Cache[K, V]) Weight() int64 {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.totalWeightLocked()
}

// Contains reports whether key is present without refreshing recency or
// updating statistics.
func (c *Cache[K, V]) Contains(key K) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	n, ok := c.items[key]
	if !ok {
		return false
	}
	if c.isExpired(n, nowNano()) {
		return false
	}
	return true
}

// Resize changes MaxWeight and immediately rebalances the segments. Growing
// widens the estimator; shrinking triggers eviction until the new capacity is
// satisfied. A non-positive newWeight returns an error.
func (c *Cache[K, V]) Resize(newWeight int64) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if newWeight <= 0 {
		return errors.New("wtinylfu: new weight must be positive")
	}

	c.maxWeight = newWeight
	sample := c.sketch.sampleSize
	if !c.customSample {
		sample = 10 * newWeight
	}
	c.sketch.ensureWidth(newWeight, sample)
	c.recomputeQuotas()
	c.rebalanceLocked()
	c.enforceCapacityLocked()
	return nil
}

// rebalanceLocked migrates nodes that fall outside freshly computed quotas.
// Window overflow is processed through the normal admission duel so frequency
// policy stays consistent with steady-state writes.
func (c *Cache[K, V]) rebalanceLocked() {
	for c.window.weight > c.windowQuota {
		candidate := c.window.back()
		if candidate == nil {
			break
		}
		c.window.remove(candidate)
		candidate.seg = segNone
		c.admitCandidate(candidate)
	}
	for c.protected.weight > c.protectedQuota && c.protectedQuota > 0 {
		victim := c.protected.back()
		if victim == nil {
			break
		}
		c.protected.remove(victim)
		c.probation.pushFront(victim)
		victim.seg = segProbation
	}
}

// AdaptHillClimber runs one Hill Climber adaptation on demand, recomputes the
// quotas and immediately migrates any out-of-bounds nodes. It returns the new
// Window percentage. The janitor calls this automatically when enabled.
func (c *Cache[K, V]) AdaptHillClimber() float64 {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.adaptLocked()
}

func (c *Cache[K, V]) adaptLocked() float64 {
	c.windowPct = c.climber.adapt()
	c.recomputeQuotas()
	c.rebalanceLocked()
	c.enforceCapacityLocked()
	return c.windowPct
}

// Cleanup removes every entry whose TTL has elapsed.
func (c *Cache[K, V]) Cleanup() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.cleanupLocked()
}

func (c *Cache[K, V]) cleanupLocked() int {
	now := nowNano()
	removed := 0
	for _, n := range c.items {
		if c.isExpired(n, now) {
			c.removeNode(n, EvictedExpired)
			c.expired++
			removed++
		}
	}
	return removed
}

func (c *Cache[K, V]) runJanitor(interval time.Duration) {
	defer close(c.janitorDone)
	ticker := time.NewTicker(interval)
	defer ticker.Stop()
	for {
		select {
		case <-c.janitorStop:
			return
		case <-ticker.C:
			c.mu.Lock()
			c.cleanupLocked()
			c.adaptLocked()
			c.mu.Unlock()
		}
	}
}

// Close stops the background janitor goroutine if one was started.
func (c *Cache[K, V]) Close() {
	c.stopOnce.Do(func() {
		if c.janitorStop != nil {
			close(c.janitorStop)
			<-c.janitorDone
		}
	})
}

// Stats returns a point-in-time counter and quota snapshot.
func (c *Cache[K, V]) Stats() Stats {
	c.mu.Lock()
	defer c.mu.Unlock()
	return Stats{
		Hits:            c.hits,
		Misses:          c.misses,
		Evicted:         c.evicted,
		EvictedRejected: c.rejected,
		Expired:         c.expired,
		WindowWeight:    c.window.weight,
		ProbationWeight: c.probation.weight,
		ProtectedWeight: c.protected.weight,
		WindowQuota:     c.windowQuota,
		ProbationQuota:  c.probationQuota,
		ProtectedQuota:  c.protectedQuota,
		WindowPercent:   c.windowPct,
	}
}

// HitRate returns the cumulative hit rate in [0,1].
func (c *Cache[K, V]) HitRate() float64 {
	c.mu.Lock()
	defer c.mu.Unlock()
	total := c.hits + c.misses
	if total == 0 {
		return 0
	}
	return float64(c.hits) / float64(total)
}
