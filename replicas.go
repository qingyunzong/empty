package boundedhash

import (
	"fmt"
	"sync"
)

// ReplicaPolicy describes R-way replica placement and fault-domain isolation.
type ReplicaPolicy struct {
	// Count is the number of distinct physical nodes to reserve.
	Count int

	// MinZones requires at least this many distinct Zone values.
	MinZones int

	// MinRacks requires at least this many distinct Rack values.
	MinRacks int

	// Degrade allows falling back to physical-node-only placement when the
	// requested fault-domain constraints cannot be satisfied.
	Degrade bool
}

// ReplicaOption configures a ReplicaPolicy passed to RouteReplicas.
type ReplicaOption func(*ReplicaPolicy)

// WithZoneIsolation requires every replica to use a distinct zone.
func WithZoneIsolation() ReplicaOption {
	return func(policy *ReplicaPolicy) { policy.MinZones = policy.Count }
}

// WithRackIsolation requires every replica to use a distinct rack.
func WithRackIsolation() ReplicaOption {
	return func(policy *ReplicaPolicy) { policy.MinRacks = policy.Count }
}

// WithFaultDomainIsolation requires every replica to use both a distinct zone
// and a distinct rack.
func WithFaultDomainIsolation() ReplicaOption {
	return func(policy *ReplicaPolicy) {
		policy.MinZones = policy.Count
		policy.MinRacks = policy.Count
	}
}

// WithMinimumZones requires at least n distinct zones among the replicas.
func WithMinimumZones(n int) ReplicaOption {
	return func(policy *ReplicaPolicy) { policy.MinZones = n }
}

// WithMinimumRacks requires at least n distinct racks among the replicas.
func WithMinimumRacks(n int) ReplicaOption {
	return func(policy *ReplicaPolicy) { policy.MinRacks = n }
}

// WithDegradeOnDomainShortage permits best-effort placement when strict
// fault-domain isolation is impossible. The returned ReplicaSet is marked
// Degraded.
func WithDegradeOnDomainShortage() ReplicaOption {
	return func(policy *ReplicaPolicy) { policy.Degrade = true }
}

func (p ReplicaPolicy) validate() error {
	if p.Count < 1 {
		return fmt.Errorf("%w: replica count must be >= 1, got %d", ErrInvalidReplicaCount, p.Count)
	}
	if p.MinZones < 0 || p.MinZones > p.Count {
		return fmt.Errorf("%w: MinZones=%d must be in [0,%d]", ErrInvalidReplicaCount, p.MinZones, p.Count)
	}
	if p.MinRacks < 0 || p.MinRacks > p.Count {
		return fmt.Errorf("%w: MinRacks=%d must be in [0,%d]", ErrInvalidReplicaCount, p.MinRacks, p.Count)
	}
	return nil
}

// ReplicaSet is the result of an R-replica routing operation. Each lease
// represents one reserved physical replica and must be released when the write
// or cache operation completes.
type ReplicaSet struct {
	Key      string
	Policy   ReplicaPolicy
	Leases   []*Lease
	Degraded bool
	Reason   string

	releaseOnce sync.Once
}

// NodeIDs returns the selected physical node IDs in ring traversal order.
func (s *ReplicaSet) NodeIDs() []NodeID {
	ids := make([]NodeID, 0, len(s.Leases))
	for _, lease := range s.Leases {
		ids = append(ids, lease.NodeID())
	}
	return ids
}

// Zones returns the selected zone values in selection order.
func (s *ReplicaSet) Zones() []Zone {
	zones := make([]Zone, 0, len(s.Leases))
	for _, lease := range s.Leases {
		zones = append(zones, lease.Node().Zone())
	}
	return zones
}

// Racks returns the selected rack values in selection order.
func (s *ReplicaSet) Racks() []Rack {
	racks := make([]Rack, 0, len(s.Leases))
	for _, lease := range s.Leases {
		racks = append(racks, lease.Node().Rack())
	}
	return racks
}

// Release releases every replica lease exactly once at the set level.
// Individual Lease.Release calls are also safe and idempotent.
func (s *ReplicaSet) Release() {
	s.releaseOnce.Do(func() {
		for _, lease := range s.Leases {
			lease.Release()
		}
	})
}

// RouteReplicas selects count distinct physical nodes by clockwise ring
// traversal and enforces the optional zone/rack constraints. Successful
// selections reserve bounded load on every replica.
func (r *Router) RouteReplicas(key string, count int, options ...ReplicaOption) (*ReplicaSet, error) {
	policy := ReplicaPolicy{Count: count}
	for _, option := range options {
		option(&policy)
	}
	if err := policy.validate(); err != nil {
		return nil, err
	}

	set, err := r.selectReplicas(key, policy, true)
	if err == nil {
		return set, nil
	}

	if !policy.Degrade || (policy.MinZones == 0 && policy.MinRacks == 0) {
		return nil, err
	}

	relaxed, fallbackErr := r.selectReplicas(key, policy, false)
	if fallbackErr != nil {
		return nil, fallbackErr
	}
	relaxed.Degraded = true
	relaxed.Reason = err.Error()
	return relaxed, nil
}

func (r *Router) selectReplicas(key string, policy ReplicaPolicy, enforceDomains bool) (*ReplicaSet, error) {
	ring := r.ring.Load()
	if ring == nil || len(ring.Entries) == 0 {
		return nil, ErrNoNodes
	}

	start := ring.StartIndex(key)
	usedNodes := make(map[NodeID]struct{}, policy.Count)
	zoneCounts := make(map[Zone]int)
	rackCounts := make(map[Rack]int)
	reserved := make([]*Node, 0, policy.Count)

	r.admitMu.Lock()
	defer r.admitMu.Unlock()
	currentTotal := r.totalLoad.Load()

	for offset := 0; offset < len(ring.Entries); offset++ {
		entry := ring.Entries[(start+offset)%len(ring.Entries)]
		node := entry.Node
		if node == nil {
			continue
		}
		if _, used := usedNodes[node.ID()]; used {
			continue
		}

		if enforceDomains {
			if len(zoneCounts) < policy.MinZones {
				if _, exists := zoneCounts[node.Zone()]; exists {
					continue
				}
			}
			if len(rackCounts) < policy.MinRacks {
				if _, exists := rackCounts[node.Rack()]; exists {
					continue
				}
			}
		}

		if !node.accepting() {
			continue
		}

		projectedTotal := currentTotal + 1
		capacity := r.capacityLocked(node, ring, projectedTotal)
		if node.load.Load()+1 > capacity {
			continue
		}

		r.commitReservationLocked(node)
		currentTotal = projectedTotal
		reserved = append(reserved, node)
		usedNodes[node.ID()] = struct{}{}
		zoneCounts[node.Zone()]++
		rackCounts[node.Rack()]++

		if len(reserved) == policy.Count {
			leases := make([]*Lease, 0, policy.Count)
			for _, selected := range reserved {
				leases = append(leases, &Lease{
					router:  r,
					node:    selected,
					key:     key,
					counter: r.keyMetrics.acquire(key),
				})
			}
			return &ReplicaSet{Key: key, Policy: policy, Leases: leases}, nil
		}
	}

	for _, node := range reserved {
		r.rollbackReservationLocked(node)
	}
	if enforceDomains && (policy.MinZones > 0 || policy.MinRacks > 0) {
		return nil, fmt.Errorf("%w: key=%q replicas=%d min_zones=%d min_racks=%d",
			ErrInsufficientFaultDomains, key, policy.Count, policy.MinZones, policy.MinRacks)
	}
	return nil, fmt.Errorf("%w: key=%q replicas=%d", ErrNoAvailableNode, key, policy.Count)
}
