package boundedhash

import (
	"fmt"
	"math/big"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
)

// Router is an embeddable bounded-load consistent-hash router. Its ring snapshot
// is immutable and read without a lock; topology changes atomically swap the
// snapshot. Per-node load counters are atomic, while admitMu makes the
// check-and-increment capacity transition linearizable.
type Router struct {
	cfg        Config
	factorRat  *big.Rat
	topoMu     sync.RWMutex
	nodes      map[NodeID]*Node
	ring       atomic.Pointer[Ring]
	generation atomic.Uint64

	totalLoad atomic.Int64
	admitMu   sync.Mutex

	keyMetrics *keyMetricRegistry
}

// NewRouter creates a router with the supplied options.
func NewRouter(options ...Option) (*Router, error) {
	cfg := DefaultConfig()
	for _, option := range options {
		option(&cfg)
	}
	if err := validateConfig(&cfg); err != nil {
		return nil, err
	}

	factorRat, ok := ratFromFloat(cfg.LoadFactor)
	if !ok || factorRat.Sign() <= 0 {
		return nil, fmt.Errorf("%w: load factor is not a valid rational", ErrInvalidConfig)
	}

	router := &Router{
		cfg:        cfg,
		factorRat:  factorRat,
		nodes:      make(map[NodeID]*Node),
		keyMetrics: newKeyMetricRegistry(cfg.TrackKeyMetrics),
	}
	router.ring.Store(&Ring{})
	return router, nil
}

// NewRouterWithNodes creates a router and adds all initial nodes.
func NewRouterWithNodes(configs []NodeConfig, options ...Option) (*Router, error) {
	router, err := NewRouter(options...)
	if err != nil {
		return nil, err
	}
	for _, config := range configs {
		if _, err := router.AddNode(config); err != nil {
			return nil, err
		}
	}
	return router, nil
}

// Config returns the router's effective configuration.
func (r *Router) Config() Config { return r.cfg }

// AddNode adds a weighted physical node and rebuilds the immutable ring.
func (r *Router) AddNode(config NodeConfig) (*Node, error) {
	normalized, err := normalizeNodeConfig(config, r.cfg.VirtualNodesPerWeight)
	if err != nil {
		return nil, err
	}
	weightRat, ok := ratFromFloat(normalized.Weight)
	if !ok {
		return nil, fmt.Errorf("%w: invalid weight %v", ErrInvalidConfig, normalized.Weight)
	}

	r.topoMu.Lock()
	defer r.topoMu.Unlock()
	if existing, ok := r.nodes[normalized.ID]; ok && !existing.removed.Load() {
		return nil, fmt.Errorf("%w: %q", ErrNodeExists, normalized.ID)
	}

	node := &Node{config: normalized, weightRat: weightRat}
	r.nodes[normalized.ID] = node
	r.rebuildRingLocked()
	return node, nil
}

// RemoveNode removes a node from the active ring. Existing leases retain their
// node pointer and continue to release their in-flight reservations.
func (r *Router) RemoveNode(id NodeID) error {
	r.topoMu.Lock()
	defer r.topoMu.Unlock()
	node, ok := r.nodes[id]
	if !ok || node.removed.Load() {
		return fmt.Errorf("%w: %q", ErrNodeNotFound, id)
	}
	node.removed.Store(true)
	node.draining.Store(true)
	r.rebuildRingLocked()
	return nil
}

// DrainNode marks a node as unwilling to accept new reservations. The node
// remains visible in ring traversal order so callers can observe deterministic
// clockwise overflow; in-flight leases are unaffected and release normally.
func (r *Router) DrainNode(id NodeID) error {
	r.topoMu.Lock()
	defer r.topoMu.Unlock()
	node, ok := r.nodes[id]
	if !ok || node.removed.Load() {
		return fmt.Errorf("%w: %q", ErrNodeNotFound, id)
	}
	node.draining.Store(true)
	return nil
}

// UndrainNode clears a drain marker.
func (r *Router) UndrainNode(id NodeID) error {
	r.topoMu.Lock()
	defer r.topoMu.Unlock()
	node, ok := r.nodes[id]
	if !ok || node.removed.Load() {
		return fmt.Errorf("%w: %q", ErrNodeNotFound, id)
	}
	node.draining.Store(false)
	return nil
}

// GetNode returns a node by ID, including removed nodes that still own leases.
func (r *Router) GetNode(id NodeID) (*Node, bool) {
	r.topoMu.RLock()
	defer r.topoMu.RUnlock()
	node, ok := r.nodes[id]
	return node, ok
}

// ListNodes returns all currently non-removed nodes sorted by ID.
func (r *Router) ListNodes() []*Node {
	r.topoMu.RLock()
	defer r.topoMu.RUnlock()
	nodes := make([]*Node, 0, len(r.nodes))
	for _, node := range r.nodes {
		if !node.removed.Load() {
			nodes = append(nodes, node)
		}
	}
	sort.Slice(nodes, func(i, j int) bool { return nodes[i].ID() < nodes[j].ID() })
	return nodes
}

// RingSnapshot returns the current immutable ring.
func (r *Router) RingSnapshot() *Ring { return r.ring.Load() }

// TotalLoad returns the sum of all active reservations across all nodes,
// including reservations on draining or recently removed nodes.
func (r *Router) TotalLoad() int64 { return r.totalLoad.Load() }

// NodeLoad returns the in-flight load of one node.
func (r *Router) NodeLoad(id NodeID) (int64, bool) {
	node, ok := r.GetNode(id)
	if !ok {
		return 0, false
	}
	return node.Load(), true
}

// Capacity returns the current formula ceiling for a node using the router's
// current total active load and the current ring weight sum.
func (r *Router) Capacity(id NodeID) int64 {
	ring := r.ring.Load()
	node, ok := r.GetNode(id)
	if ring == nil || !ok || ring.TotalWeightRat == nil {
		return 0
	}
	return capacityAt(r.TotalLoad(), node.weightRat, ring.TotalWeightRat, r.factorRat)
}

// CapacityAt returns the formula ceiling for id if the cluster total load were
// totalLoad. It is primarily useful for monitoring and tests.
func (r *Router) CapacityAt(id NodeID, totalLoad int64) int64 {
	ring := r.ring.Load()
	node, ok := r.GetNode(id)
	if ring == nil || !ok || ring.TotalWeightRat == nil {
		return 0
	}
	return capacityAt(totalLoad, node.weightRat, ring.TotalWeightRat, r.factorRat)
}

// Stats returns a consistent-ish point-in-time snapshot for monitoring.
func (r *Router) Stats() Stats {
	ring := r.ring.Load()
	nodes := r.ListNodes()
	stats := Stats{
		Generation:  ring.Generation,
		TotalLoad:   r.TotalLoad(),
		NodeCount:   len(nodes),
		RingEntries: len(ring.Entries),
		Nodes:       make([]NodeStat, 0, len(nodes)),
	}
	for _, node := range nodes {
		stats.Nodes = append(stats.Nodes, NodeStat{
			ID:           node.ID(),
			Zone:         node.Zone(),
			Rack:         node.Rack(),
			Weight:       node.Weight(),
			Load:         node.Load(),
			Capacity:     r.Capacity(node.ID()),
			Draining:     node.Draining(),
			Removed:      node.Removed(),
			VirtualNodes: ring.VirtualNodeCount(node.ID()),
		})
	}
	stats.HotKeys = r.HotKeys(1, 10)
	return stats
}

// Stats is the monitoring snapshot returned by Router.Stats.
type Stats struct {
	Generation  uint64
	TotalLoad   int64
	NodeCount   int
	RingEntries int
	Nodes       []NodeStat
	HotKeys     []KeyStat
}

// Lease is one bounded-load reservation. Always call Release when the request
// or cache operation completes, typically with defer.
type Lease struct {
	router  *Router
	node    *Node
	key     string
	counter *keyCounter
	once    sync.Once
}

// NodeID returns the reserved physical node.
func (l *Lease) NodeID() NodeID { return l.node.ID() }

// Key returns the routing key.
func (l *Lease) Key() string { return l.key }

// Node returns the reserved live node.
func (l *Lease) Node() *Node { return l.node }

// Release returns the reservation and decrements in-flight and key metrics.
// It is safe to call multiple times.
func (l *Lease) Release() {
	l.once.Do(func() {
		l.router.releaseNode(l.node)
		l.counter.release()
	})
}

// Route finds the clockwise first ring candidate for key, skips full or
// unavailable physical nodes, atomically reserves one bounded slot, and
// returns a lease. The lease MUST be released after the request finishes.
func (r *Router) Route(key string) (*Lease, error) {
	ring := r.ring.Load()
	if ring == nil || len(ring.Entries) == 0 {
		return nil, ErrNoNodes
	}

	start := ring.StartIndex(key)
	attempted := make(map[NodeID]struct{}, 8)
	reasons := make([]string, 0, 8)

	// The complete scan-and-commit decision is one admission transaction.
	// Ring reads remain lock-free; this short critical section makes the
	// capacity decision linearizable with concurrent releases and commits.
	r.admitMu.Lock()
	defer r.admitMu.Unlock()
	currentTotal := r.totalLoad.Load()

	for offset := 0; offset < len(ring.Entries); offset++ {
		entry := ring.Entries[(start+offset)%len(ring.Entries)]
		node := entry.Node
		if node == nil {
			continue
		}
		if _, seen := attempted[node.ID()]; seen {
			continue
		}
		attempted[node.ID()] = struct{}{}
		if !node.accepting() {
			reasons = append(reasons, fmt.Sprintf("%s:unavailable", node.ID()))
			continue
		}

		projectedTotal := currentTotal + 1
		capacity := r.capacityLocked(node, ring, projectedTotal)
		load := node.load.Load()
		if load+1 > capacity {
			reasons = append(reasons, fmt.Sprintf("%s:full(load=%d,cap=%d)", node.ID(), load, capacity))
			continue
		}

		r.commitReservationLocked(node)
		currentTotal = projectedTotal
		return &Lease{
			router:  r,
			node:    node,
			key:     key,
			counter: r.keyMetrics.acquire(key),
		}, nil
	}

	return nil, fmt.Errorf("%w: key %q attempts=[%s]", ErrNoAvailableNode, key, strings.Join(reasons, ","))
}

func (r *Router) capacityLocked(node *Node, ring *Ring, projectedTotal int64) int64 {
	return capacityAt(projectedTotal, node.weightRat, ring.TotalWeightRat, r.factorRat)
}

func (r *Router) commitReservationLocked(node *Node) {
	node.load.Store(node.load.Load() + 1)
	r.totalLoad.Store(r.totalLoad.Load() + 1)
}

func (r *Router) rollbackReservationLocked(node *Node) {
	if current := node.load.Load(); current > 0 {
		node.load.Store(current - 1)
	}
	if currentTotal := r.totalLoad.Load(); currentTotal > 0 {
		r.totalLoad.Store(currentTotal - 1)
	}
}

func (r *Router) releaseNode(node *Node) {
	r.admitMu.Lock()
	defer r.admitMu.Unlock()

	if current := node.load.Load(); current > 0 {
		node.load.Store(current - 1)
	}
	if currentTotal := r.totalLoad.Load(); currentTotal > 0 {
		r.totalLoad.Store(currentTotal - 1)
	}
}

func (r *Router) rebuildRingLocked() {
	nodes := make([]*Node, 0, len(r.nodes))
	for _, node := range r.nodes {
		if !node.removed.Load() {
			nodes = append(nodes, node)
		}
	}
	sort.Slice(nodes, func(i, j int) bool { return nodes[i].ID() < nodes[j].ID() })

	generation := r.generation.Add(1)
	ring := buildRing(nodes, r.cfg.VirtualNodesPerWeight, generation)
	r.ring.Store(ring)
}
