package volbinding

import (
	"fmt"
	"sort"
)

// Reserve atomically commits plan for pod. It re-validates every static PV
// occupancy and every dynamic pool quota under the write lock, so concurrent
// Pods can never double-book a PV or oversubscribe a pool. On failure no state
// is mutated.
func (b *Binder) Reserve(pod PodKey, plan *BindingPlan) error {
	b.mu.Lock()
	defer b.mu.Unlock()

	if _, exists := b.reservedPods[pod]; exists {
		return fmt.Errorf("%w: pod %s", ErrAlreadyReserved, pod)
	}
	node, ok := b.nodes[plan.Node]
	if !ok {
		return unsched("unknown node %q", plan.Node)
	}

	// Phase 1: validate everything against live reservation state.
	requestedPV := make(map[string]AccessMode)
	requestedPool := make(map[string]int64)

	for _, cp := range plan.Claims {
		switch {
		case cp.Static != nil:
			pv, ok := b.pvs[cp.Static.PVName]
			if !ok {
				return fmt.Errorf("%w: PV %s disappeared", ErrConflict, cp.Static.PVName)
			}
			if pv.StorageClass == "" {
				return fmt.Errorf("%w: PV %s has no StorageClass", ErrConflict, pv.Name)
			}
			if !affinityMatches(pv.NodeAffinity, node.Labels) {
				return fmt.Errorf("%w: PV %s no longer matches node %s topology", ErrConflict, pv.Name, plan.Node)
			}
			mode := cp.Static.AccessMode
			if !b.pvAvailableFor(pv, mode) {
				return fmt.Errorf("%w: static PV %s already locked", ErrConflict, pv.Name)
			}
			if _, dup := requestedPV[pv.Name]; dup {
				return fmt.Errorf("%w: PV %s assigned to two claims of pod %s", ErrConflict, pv.Name, pod)
			}
			requestedPV[pv.Name] = mode
		case cp.Dynamic != nil:
			pool, ok := b.pools[cp.Dynamic.PoolName]
			if !ok {
				return fmt.Errorf("%w: storage pool %s disappeared", ErrConflict, cp.Dynamic.PoolName)
			}
			if !matchAll(pool.Topology, node.Labels) {
				return fmt.Errorf("%w: pool %s topology rejects node %s", ErrConflict, pool.Name, plan.Node)
			}
			requestedPool[pool.Name] += cp.Dynamic.Size
		default:
			// Bound PV or immediate-mode claim: nothing to reserve.
		}
	}

	// Aggregate quota check: single volumes may fit while their sum does not.
	poolNames := make([]string, 0, len(requestedPool))
	for name := range requestedPool {
		poolNames = append(poolNames, name)
	}
	sort.Strings(poolNames)
	for _, name := range poolNames {
		pool := b.pools[name]
		if b.poolUsed[name]+requestedPool[name] > pool.Capacity {
			return fmt.Errorf("%w: pool %s quota %d exceeded by requested %d (already used %d)",
				ErrConflict, name, pool.Capacity, requestedPool[name], b.poolUsed[name])
		}
	}

	// Phase 2: commit. All operations are local map updates under the same
	// write lock, hence atomic relative to other schedulers.
	res := &reservation{pod: pod, node: plan.Node, static: make(map[string]AccessMode)}
	for name, mode := range requestedPV {
		if b.pvOwners[name] == nil {
			b.pvOwners[name] = make(map[PodKey]bool)
		}
		b.pvOwners[name][pod] = true
		res.static[name] = mode
	}
	for name, size := range requestedPool {
		b.poolUsed[name] += size
		if b.podPoolUsage[pod] == nil {
			b.podPoolUsage[pod] = make(map[string]int64)
		}
		b.podPoolUsage[pod][name] += size
	}
	b.reservedPods[pod] = res
	return nil
}

// Unreserve releases every resource held by pod. It is idempotent: reserving,
// unreserving and unreserving again leaves the Binder in the same state.
func (b *Binder) Unreserve(pod PodKey) {
	b.mu.Lock()
	defer b.mu.Unlock()

	res, ok := b.reservedPods[pod]
	if !ok {
		return
	}
	for pvName := range res.static {
		delete(b.pvOwners[pvName], pod)
		if len(b.pvOwners[pvName]) == 0 {
			delete(b.pvOwners, pvName)
		}
	}
	for poolName, size := range b.podPoolUsage[pod] {
		b.poolUsed[poolName] -= size
		if b.poolUsed[poolName] <= 0 {
			delete(b.poolUsed, poolName)
		}
	}
	delete(b.podPoolUsage, pod)
	delete(b.reservedPods, pod)
}
