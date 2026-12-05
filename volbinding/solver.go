package volbinding

import (
	"sort"
)

// staticOption is one candidate PV for a delayed claim on a node.
type staticOption struct {
	pv         *PersistentVolume
	accessMode AccessMode
}

// dynamicDemand accumulates dynamic provisioning requested during a DFS path.
type dynamicDemand struct {
	claim *PersistentVolumeClaim
	size  int64
}

// solverState is the mutable context of one DFS search.
type solverState struct {
	binder    *Binder
	node      *Node
	claims    []*PersistentVolumeClaim
	readOnly  map[ClaimKey]bool
	options   [][]staticOption
	pvByClaim map[ClaimKey]*PersistentVolume
	dynamic   map[ClaimKey]*dynamicDemand

	usedPV map[string]bool

	bestStaticCount int
	bestStaticWaste int64
	bestDynamicSize int64
	bestPVByClaim   map[ClaimKey]*PersistentVolume
	bestDynamic     map[ClaimKey]*dynamicDemand
}

// solveDelayed jointly matches every WaitForFirstConsumer claim for a node.
//
// The search maximizes static PV usage (avoids dynamic provisioning when a
// compatible PV exists), then minimizes static capacity waste (smallest
// fitting PV per claim), and finally minimizes dynamically provisioned bytes.
// A single PV can never satisfy two claims of the same Pod, and all dynamic
// requests must fit the remaining quota of topology-compatible pools.
func (b *Binder) solveDelayed(claims []*PersistentVolumeClaim, readOnly map[ClaimKey]bool, node *Node) ([]ClaimPlan, error) {
	ordered := append([]*PersistentVolumeClaim(nil), claims...)
	sort.SliceStable(ordered, func(i, j int) bool {
		if ordered[i].Size != ordered[j].Size {
			return ordered[i].Size > ordered[j].Size
		}
		if ordered[i].Name != ordered[j].Name {
			return ordered[i].Name < ordered[j].Name
		}
		return ordered[i].Namespace < ordered[j].Namespace
	})

	state := &solverState{
		binder:    b,
		node:      node,
		claims:    ordered,
		readOnly:  readOnly,
		pvByClaim: make(map[ClaimKey]*PersistentVolume),
		dynamic:   make(map[ClaimKey]*dynamicDemand),
		usedPV:    make(map[string]bool),
	}
	state.options = make([][]staticOption, len(ordered))

	for i, pvc := range ordered {
		opts, err := b.staticCandidates(pvc, readOnly[pvc.Key()], node)
		if err != nil {
			return nil, err
		}
		state.options[i] = opts
	}

	if !state.dfs(0) {
		return nil, unsched("no static PV combination or dynamic provisioning capacity fits pod claims on node %s", node.Name)
	}

	poolForClaim, err := b.assignDynamicPools(node, state.bestDynamic)
	if err != nil {
		return nil, err
	}

	plans := make([]ClaimPlan, 0, len(ordered))
	for _, pvc := range ordered {
		key := pvc.Key()
		plan := ClaimPlan{Claim: key, Size: pvc.Size}
		if pv := state.bestPVByClaim[key]; pv != nil {
			mode, _ := selectedAccessMode(pv, pvc, readOnly[key])
			plan.Static = &StaticBinding{PVName: pv.Name, AccessMode: mode}
		} else if demand := state.bestDynamic[key]; demand != nil {
			plan.Dynamic = &DynamicBinding{PoolName: poolForClaim[key], Size: demand.size}
		}
		plans = append(plans, plan)
	}
	return plans, nil
}

// staticCandidates lists every currently usable static PV for one claim,
// ordered smallest-first so the first fit is the least wasteful.
func (b *Binder) staticCandidates(pvc *PersistentVolumeClaim, readOnly bool, node *Node) ([]staticOption, error) {
	var options []staticOption
	for _, pv := range b.pvs {
		if pv.StorageClass != pvc.StorageClass {
			continue
		}
		if pv.Capacity < pvc.Size {
			continue
		}
		if !affinityMatches(pv.NodeAffinity, node.Labels) {
			continue
		}
		mode, ok := selectedAccessMode(pv, pvc, readOnly)
		if !ok {
			continue
		}
		if !b.pvAvailableFor(pv, mode) {
			continue
		}
		options = append(options, staticOption{pv: pv, accessMode: mode})
	}
	if len(options) == 0 && !b.dynamicAvailable(pvc, node) {
		return nil, unsched("claim %s has no usable static PV and no dynamic provisioning path on node %s", pvc.Key(), node.Name)
	}
	sort.SliceStable(options, func(i, j int) bool {
		if options[i].pv.Capacity != options[j].pv.Capacity {
			return options[i].pv.Capacity < options[j].pv.Capacity
		}
		return options[i].pv.Name < options[j].pv.Name
	})
	return options, nil
}

// pvAvailableFor checks current reservation ownership. Exclusive PVs accept a
// single owner; ROX PVs may be shared by many read-only holders.
func (b *Binder) pvAvailableFor(pv *PersistentVolume, mode AccessMode) bool {
	owners := b.pvOwners[pv.Name]
	if len(owners) == 0 {
		return true
	}
	if mode != ModeROX {
		return false
	}
	// All current holders must also be using the PV read-only.
	for owner := range owners {
		if b.reservedPods[owner].static[pv.Name] != ModeROX {
			return false
		}
	}
	return true
}

// dynamicAvailable reports whether the claim's class allows provisioning on
// the node topology through at least one matching pool with free quota.
func (b *Binder) dynamicAvailable(pvc *PersistentVolumeClaim, node *Node) bool {
	sc, ok := b.classes[pvc.StorageClass]
	if !ok || sc.BindingMode != BindingWaitForFirstConsumer {
		return false
	}
	if len(sc.AllowedTopologies) > 0 && !matchAll(sc.AllowedTopologies, node.Labels) {
		return false
	}
	for _, pool := range b.pools {
		if !b.poolEligible(pool, pvc, node) {
			continue
		}
		if pool.Capacity-b.poolUsed[pool.Name] >= pvc.Size {
			return true
		}
	}
	return false
}

// poolEligible reports whether pool may provision pvc on node: same class and
// matching pool topology.
func (b *Binder) poolEligible(pool *StoragePool, pvc *PersistentVolumeClaim, node *Node) bool {
	if pool.StorageClass != pvc.StorageClass {
		return false
	}
	return matchAll(pool.Topology, node.Labels)
}

// dfs performs the joint static/dynamic assignment search with branch-and-bound.
func (s *solverState) dfs(idx int) bool {
	if idx == len(s.claims) {
		return s.commitLeaf()
	}
	pvc := s.claims[idx]
	key := pvc.Key()

	// Branch 1: assign a static PV (smallest, least wasteful first).
	for _, opt := range s.options[idx] {
		if s.usedPV[opt.pv.Name] {
			continue
		}
		s.usedPV[opt.pv.Name] = true
		s.pvByClaim[key] = opt.pv
		s.dfs(idx + 1)
		delete(s.pvByClaim, key)
		delete(s.usedPV, opt.pv.Name)
	}

	// Branch 2: dynamic provisioning (only when class/pool topology permits).
	if s.dynamicAllowed(pvc) {
		s.dynamic[key] = &dynamicDemand{claim: pvc, size: pvc.Size}
		if s.dynamicFeasible() {
			s.dfs(idx + 1)
		}
		delete(s.dynamic, key)
	}

	return s.bestPVByClaim != nil
}

// dynamicAllowed mirrors dynamicAvailable but reuses the search's binder/node.
func (s *solverState) dynamicAllowed(pvc *PersistentVolumeClaim) bool {
	return s.binder.dynamicAvailable(pvc, s.node)
}

// dynamicFeasible checks that every pool can still absorb the aggregated
// dynamic demand of the current DFS path (multi-volume aggregate quota).
func (s *solverState) dynamicFeasible() bool {
	keys := make([]ClaimKey, 0, len(s.dynamic))
	for key := range s.dynamic {
		keys = append(keys, key)
	}
	sort.Slice(keys, func(i, j int) bool {
		if keys[i].Namespace != keys[j].Namespace {
			return keys[i].Namespace < keys[j].Namespace
		}
		return keys[i].Name < keys[j].Name
	})
	extra := make(map[string]int64)
	var assign func(int) bool
	assign = func(idx int) bool {
		if idx == len(keys) {
			return true
		}
		demand := s.dynamic[keys[idx]]
		for _, pool := range s.eligiblePools(demand.claim) {
			if pool.Capacity-(s.binder.poolUsed[pool.Name]+extra[pool.Name]) < demand.size {
				continue
			}
			extra[pool.Name] += demand.size
			if assign(idx + 1) {
				return true
			}
			extra[pool.Name] -= demand.size
		}
		return false
	}
	return assign(0)
}

// eligiblePools lists pools matching a claim's class and the node topology,
// deterministic by name.
func (s *solverState) eligiblePools(pvc *PersistentVolumeClaim) []*StoragePool {
	pools := make([]*StoragePool, 0)
	for _, pool := range s.binder.pools {
		if s.binder.poolEligible(pool, pvc, s.node) {
			pools = append(pools, pool)
		}
	}
	sort.Slice(pools, func(i, j int) bool { return pools[i].Name < pools[j].Name })
	return pools
}

// commitLeaf compares a complete assignment against the incumbent.
func (s *solverState) commitLeaf() bool {
	staticCount := len(s.pvByClaim)
	var staticWaste int64
	for key, pv := range s.pvByClaim {
		staticWaste += pv.Capacity - s.claimSize(key)
	}
	var dynamicSize int64
	for _, demand := range s.dynamic {
		dynamicSize += demand.size
	}

	if s.bestPVByClaim != nil && !s.better(staticCount, staticWaste, dynamicSize) {
		return false
	}
	s.bestStaticCount = staticCount
	s.bestStaticWaste = staticWaste
	s.bestDynamicSize = dynamicSize
	s.bestPVByClaim = clonePVMap(s.pvByClaim)
	s.bestDynamic = cloneDynamicMap(s.dynamic)
	return true
}

// better ranks solutions: more static bindings, then less static waste, then
// less dynamic capacity, then a stable lexicographic tie-break.
func (s *solverState) better(staticCount int, staticWaste, dynamicSize int64) bool {
	if staticCount != s.bestStaticCount {
		return staticCount > s.bestStaticCount
	}
	if staticWaste != s.bestStaticWaste {
		return staticWaste < s.bestStaticWaste
	}
	if dynamicSize != s.bestDynamicSize {
		return dynamicSize < s.bestDynamicSize
	}
	return s.lexicographicWins()
}

// lexicographicWins gives a deterministic ordering when metrics tie by
// comparing chosen PV names claim-by-claim.
func (s *solverState) lexicographicWins() bool {
	for _, pvc := range s.claims {
		key := pvc.Key()
		cur := s.pvByClaim[key]
		best := s.bestPVByClaim[key]
		switch {
		case cur == nil && best == nil:
			continue
		case cur == nil:
			return false
		case best == nil:
			return true
		case cur.Name != best.Name:
			return cur.Name < best.Name
		}
	}
	return false
}

func (s *solverState) claimSize(key ClaimKey) int64 {
	for _, pvc := range s.claims {
		if pvc.Key() == key {
			return pvc.Size
		}
	}
	return 0
}

func clonePVMap(in map[ClaimKey]*PersistentVolume) map[ClaimKey]*PersistentVolume {
	out := make(map[ClaimKey]*PersistentVolume, len(in))
	for k, v := range in {
		out[k] = v
	}
	return out
}

func cloneDynamicMap(in map[ClaimKey]*dynamicDemand) map[ClaimKey]*dynamicDemand {
	out := make(map[ClaimKey]*dynamicDemand, len(in))
	for k, v := range in {
		cp := *v
		out[k] = &cp
	}
	return out
}

// assignDynamicPools selects a concrete pool for every dynamic claim of the
// chosen solution, consuming the most-balanced eligible pool first.
func (b *Binder) assignDynamicPools(node *Node, dynamic map[ClaimKey]*dynamicDemand) (map[ClaimKey]string, error) {
	used := make(map[string]int64)
	result := make(map[ClaimKey]string)

	keys := make([]ClaimKey, 0, len(dynamic))
	for key := range dynamic {
		keys = append(keys, key)
	}
	sort.Slice(keys, func(i, j int) bool {
		if keys[i].Namespace != keys[j].Namespace {
			return keys[i].Namespace < keys[j].Namespace
		}
		return keys[i].Name < keys[j].Name
	})

	for _, key := range keys {
		demand := dynamic[key]
		var chosen *StoragePool
		var chosenFree int64 = -1
		for _, pool := range b.pools {
			if !b.poolEligible(pool, demand.claim, node) {
				continue
			}
			free := pool.Capacity - (b.poolUsed[pool.Name] + used[pool.Name])
			if free < demand.size {
				continue
			}
			if chosen == nil || free > chosenFree || (free == chosenFree && pool.Name < chosen.Name) {
				chosen, chosenFree = pool, free
			}
		}
		if chosen == nil {
			return nil, unsched("dynamic quota for claim %s exhausted on node %s", key, node.Name)
		}
		used[chosen.Name] += demand.size
		result[key] = chosen.Name
	}
	return result, nil
}
