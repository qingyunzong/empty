package volbinding

// Score weights for the 0-100 node score.
const (
	weightBalance  = 45 // remaining capacity balance across pools
	weightAffinity = 35 // reuse of node-local / zonal volumes
	weightFit      = 20 // static PV capacity waste
)

// Score ranks a feasible plan on a node. Higher is better; the value is in
// [0, 100]. Callers must pass a plan returned by Filter for the node.
//
//   - Balance: prefer nodes whose pools retain more free fraction after the
//     plan's dynamic requests are added, spreading load evenly.
//   - Affinity: prefer nodes where selected static PVs are topology-pinned to
//     the node (local disk) rather than topology-agnostic.
//   - Fit: prefer static assignments that waste the least capacity.
func (b *Binder) Score(plan *BindingPlan) int {
	b.mu.RLock()
	defer b.mu.RUnlock()

	balance := b.balanceScore(plan)
	affinity := b.affinityScore(plan)
	fit := b.fitScore(plan)

	score := (weightBalance*balance + weightAffinity*affinity + weightFit*fit) / 100
	if score < 0 {
		score = 0
	}
	if score > 100 {
		score = 100
	}
	return score
}

// balanceScore returns 0-100 based on the mean free fraction left in each pool
// after applying the plan. Pools absent from the plan contribute their current
// free fraction, so an empty plan still reflects global balance.
func (b *Binder) balanceScore(plan *BindingPlan) int {
	added := make(map[string]int64)
	for _, cp := range plan.Claims {
		if cp.Dynamic != nil {
			added[cp.Dynamic.PoolName] += cp.Dynamic.Size
		}
	}
	if len(b.pools) == 0 {
		return 50
	}
	var sum int
	for _, pool := range b.pools {
		used := b.poolUsed[pool.Name] + added[pool.Name]
		if used > pool.Capacity {
			used = pool.Capacity
		}
		free := pool.Capacity - used
		sum += int(100 * free / pool.Capacity)
	}
	return sum / len(b.pools)
}

// affinityScore returns 0-100 based on the fraction of selected static PVs
// that carry a node-pinning NodeAffinity (local/zonal affinity). Plans without
// static PVs score neutrally at 50.
func (b *Binder) affinityScore(plan *BindingPlan) int {
	var staticCount, localCount int
	for _, cp := range plan.Claims {
		if cp.Static == nil {
			continue
		}
		staticCount++
		if pv, ok := b.pvs[cp.Static.PVName]; ok && pv.NodeAffinity != nil {
			localCount++
		}
	}
	if staticCount == 0 {
		return 50
	}
	return 100 * localCount / staticCount
}

// fitScore returns 0-100 based on how tightly selected static PVs fit their
// claims: 100 means no wasted capacity, lower means oversized PVs.
func (b *Binder) fitScore(plan *BindingPlan) int {
	var requested, capacity int64
	for _, cp := range plan.Claims {
		if cp.Static == nil {
			continue
		}
		pv, ok := b.pvs[cp.Static.PVName]
		if !ok {
			continue
		}
		requested += cp.Size
		capacity += pv.Capacity
	}
	if capacity == 0 {
		return 50
	}
	score := int(100 * requested / capacity)
	if score > 100 {
		score = 100
	}
	return score
}
