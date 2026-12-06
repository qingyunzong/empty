package swiftring

import (
	"math"
	"sort"
)

// Objective coefficients. Topology penalties dominate balance and move costs
// for a single slot decision so that hierarchy dispersion is always preferred
// when a feasible alternative exists. Penalties grow with depth: a pair that
// shares a Server loses two disks to one server failure and is therefore a
// more severe collision than a pair that only shares a Region. When a Region
// collision is unavoidable (R > number of regions) the optimizer is driven
// to separate the extra replicas across Zones, then Servers, then Devices.
const (
	penaltyRegion = 1_000_000.0
	penaltyZone   = 100_000_000.0
	penaltyServer = 10_000_000_000.0
	penaltyDevice = 1_000_000_000_000.0

	// balanceWeight scales the sum of absolute target deviations (slots).
	balanceWeight = 1000.0
	// moveWeight penalizes each changed replica slot to minimize migration.
	moveWeight = 1.0

	defaultRefinePasses = 24
	improveEpsilon      = 1e-9

	// escapeOverloadThreshold gates the expensive full-reconstruction escape
	// candidate: the local search is good enough for balanced rings, while a
	// stalled local optimum (for example after a drain) can leave a device a
	// few percent over target and triggers the global reconstruction.
	escapeOverloadThreshold = 0.02
)

func pairPenalty(a, b Topology) float64 {
	switch SharedLevel(a, b) {
	case DomainRegion:
		return penaltyRegion
	case DomainZone:
		return penaltyZone
	case DomainServer:
		return penaltyServer
	case DomainDevice:
		return penaltyDevice
	default:
		return 0
	}
}

func boolFloat(v bool) float64 {
	if v {
		return 1
	}
	return 0
}

// assignMaxOverload returns the maximum positive relative excess of a
// placeable device's slot count over its weight-proportional target.
func assignMaxOverload(assign [][]int, placeable []*Device) float64 {
	counts := assignmentCounts(assign)
	targets := weightTargets(assign, placeable)
	maxOverload := 0.0
	for _, d := range placeable {
		target := targets[d.ID]
		if target <= 1e-12 {
			continue
		}
		relative := (float64(counts[d.ID]) - target) / target
		if overload := math.Max(0, relative); overload > maxOverload {
			maxOverload = overload
		}
	}
	return maxOverload
}

func cloneAssign(assign [][]int) [][]int {
	out := make([][]int, len(assign))
	for p := range assign {
		out[p] = append([]int(nil), assign[p]...)
	}
	return out
}

// extraPartSet selects exactly nExtra partitions for the fractional tail row
// using a deterministic hash ordering, so the global slot count matches
// P*replicaCount as closely as possible while remaining stable.
func extraPartSet(partitionCount int, fractional float64) map[int]bool {
	set := make(map[int]bool)
	if fractional <= 0 || partitionCount <= 0 {
		return set
	}
	nExtra := int(math.Round(fractional * float64(partitionCount)))
	if nExtra < 0 {
		nExtra = 0
	}
	if nExtra > partitionCount {
		nExtra = partitionCount
	}
	if nExtra == 0 {
		return set
	}

	type candidate struct {
		partition int
		rank      uint64
	}
	candidates := make([]candidate, partitionCount)
	for p := 0; p < partitionCount; p++ {
		candidates[p] = candidate{
			partition: p,
			rank:      splitMix64(stableHash("swiftring-extra", itoa(p))),
		}
	}
	sort.Slice(candidates, func(i, j int) bool {
		if candidates[i].rank != candidates[j].rank {
			return candidates[i].rank < candidates[j].rank
		}
		return candidates[i].partition < candidates[j].partition
	})
	for i := 0; i < nExtra; i++ {
		set[candidates[i].partition] = true
	}
	return set
}

func itoa(v int) string {
	if v == 0 {
		return "0"
	}
	neg := v < 0
	if neg {
		v = -v
	}
	var buf [24]byte
	i := len(buf)
	for v > 0 {
		i--
		buf[i] = byte('0' + v%10)
		v /= 10
	}
	if neg {
		i--
		buf[i] = '-'
	}
	return string(buf[i:])
}

// placeableDevices returns eligible devices sorted by id for deterministic
// candidate iteration.
func (b *Builder) placeableDevices() []*Device {
	out := make([]*Device, 0, len(b.devices))
	for _, d := range b.devices {
		if d.Placeable() {
			out = append(out, d)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out
}

func assignmentCounts(assign [][]int) map[int]int {
	counts := make(map[int]int)
	for _, slots := range assign {
		for _, id := range slots {
			if id >= 0 {
				counts[id]++
			}
		}
	}
	return counts
}

func totalSlots(assign [][]int) int {
	total := 0
	for _, slots := range assign {
		for _, id := range slots {
			if id >= 0 {
				total++
			}
		}
	}
	return total
}

// weightTargets returns the ideal fractional slot count per placeable device.
func weightTargets(assign [][]int, placeable []*Device) map[int]float64 {
	total := totalSlots(assign)
	weightSum := 0.0
	for _, d := range placeable {
		weightSum += d.Weight
	}
	targets := make(map[int]float64, len(placeable))
	if weightSum <= 0 {
		return targets
	}
	for _, d := range placeable {
		targets[d.ID] = float64(total) * d.Weight / weightSum
	}
	return targets
}

// deviceUsedInSlot reports whether id already occupies another slot of the
// same partition (a partition never hosts two replicas on one device).
func deviceUsedInSlot(slots []int, skipRow int, id int) bool {
	for row, existing := range slots {
		if row == skipRow {
			continue
		}
		if existing == id {
			return true
		}
	}
	return false
}

// balanceDelta is the change in sum |count-target| when moving one slot from
// old to new, multiplied by balanceWeight.
func balanceDelta(counts map[int]int, targets map[int]float64, oldID, newID int) float64 {
	delta := 0.0
	if target, ok := targets[oldID]; ok {
		current := counts[oldID]
		delta += balanceWeight * (math.Abs(float64(current-1)-target) - math.Abs(float64(current)-target))
	}
	if target, ok := targets[newID]; ok {
		current := counts[newID]
		delta += balanceWeight * (math.Abs(float64(current+1)-target) - math.Abs(float64(current)-target))
	}
	return delta
}

// greedyPlacement builds the initial assignment slot by slot. Each slot picks
// the deterministic candidate with the smallest topology-conflict plus
// quota-pressure cost while never duplicating a device inside a partition.
func (b *Builder) greedyPlacement(partitionCount, rowCount, baseReplicas int, extra map[int]bool, placeable []*Device) ([][]int, error) {
	assign := make([][]int, partitionCount)
	counts := make(map[int]int)

	planned := partitionCount*baseReplicas + len(extra)
	weightSum := 0.0
	for _, d := range placeable {
		weightSum += d.Weight
	}
	targets := make(map[int]float64, len(placeable))
	if weightSum > 0 {
		for _, d := range placeable {
			targets[d.ID] = float64(planned) * d.Weight / weightSum
		}
	}

	for p := 0; p < partitionCount; p++ {
		slots := make([]int, rowCount)
		for row := range slots {
			slots[row] = -1
		}
		used := make(map[int]bool)
		for row := 0; row < rowCount; row++ {
			if row == baseReplicas && !extra[p] {
				continue
			}
			bestID := -1
			bestCost := math.Inf(1)
			for _, d := range placeable {
				if used[d.ID] {
					continue
				}
				topoCost := 0.0
				for otherRow, otherID := range slots {
					if otherRow == row || otherID < 0 {
						continue
					}
					if other, ok := b.devices[otherID]; ok {
						topoCost += pairPenalty(d.Topology, other.Topology)
					}
				}
				postCount := counts[d.ID] + 1
				balanceCost := balanceWeight * math.Abs(float64(postCount)-targets[d.ID])
				cost := topoCost + balanceCost + float64(d.ID)*1e-9
				if cost < bestCost {
					bestCost = cost
					bestID = d.ID
				}
			}
			if bestID < 0 {
				return nil, ErrNoPlaceable
			}
			slots[row] = bestID
			used[bestID] = true
			counts[bestID]++
		}
		assign[p] = slots
	}
	return assign, nil
}

// refine runs deterministic single-slot local search over movable partitions
// until no improving move remains or the pass budget is exhausted. Locked
// partitions (movable[p] == false) are never touched. The baseline is the
// pre-rebalance assignment used to price migration volume.
func (b *Builder) refine(assign, baseline [][]int, movable []bool, placeable []*Device) error {
	partitionCount := len(assign)
	counts := assignmentCounts(assign)
	targets := weightTargets(assign, placeable)

	passes := b.maxRefinePasses
	if passes <= 0 {
		passes = defaultRefinePasses
	}

	topologyCostFor := func(p, row, deviceID int) float64 {
		candidate, ok := b.devices[deviceID]
		if !ok {
			return 0
		}
		cost := 0.0
		for otherRow, otherID := range assign[p] {
			if otherRow == row || otherID < 0 {
				continue
			}
			other, ok := b.devices[otherID]
			if !ok {
				continue
			}
			cost += pairPenalty(candidate.Topology, other.Topology)
		}
		return cost
	}

	for pass := 0; pass < passes; pass++ {
		changed := false
		for p := 0; p < partitionCount; p++ {
			if !movable[p] {
				continue
			}
			for row := 0; row < len(assign[p]); row++ {
				oldID := assign[p][row]
				if oldID < 0 {
					continue
				}
				oldDevice, oldKnown := b.devices[oldID]
				oldPlaceable := oldKnown && oldDevice.Placeable()
				baseID := baseline[p][row]
				oldTopo := topologyCostFor(p, row, oldID)
				oldMoveTerm := moveWeight * boolFloat(oldID != baseID)

				bestID := oldID
				bestDelta := 0.0
				if !oldPlaceable {
					// A slot on a drained/removed device must be relocated;
					// staying is not a valid option.
					bestID = -1
					bestDelta = math.Inf(1)
				}

				for _, candidate := range placeable {
					newID := candidate.ID
					if newID == oldID {
						continue
					}
					if deviceUsedInSlot(assign[p], row, newID) {
						continue
					}
					newTopo := topologyCostFor(p, row, newID)
					balDelta := balanceDelta(counts, targets, oldID, newID)
					newMoveTerm := moveWeight * boolFloat(newID != baseID)
					delta := (newTopo - oldTopo) + balDelta + (newMoveTerm - oldMoveTerm)
					if delta < bestDelta-improveEpsilon {
						bestDelta = delta
						bestID = newID
					}
				}

				switch {
				case bestID >= 0 && bestID != oldID:
					assign[p][row] = bestID
					counts[oldID]--
					counts[bestID]++
					changed = true
				case bestID < 0:
					return ErrNoPlaceable
				}
			}
		}
		if !changed {
			break
		}
	}
	return nil
}

// objectiveCost scores a complete assignment with the same terms used by the
// local search: hierarchical topology conflicts, weight-proportional balance
// deviation and migration volume relative to the pre-rebalance baseline.
func objectiveCost(b *Builder, assign, baseline [][]int, targets map[int]float64) float64 {
	counts := assignmentCounts(assign)
	cost := 0.0
	for p := 0; p < len(assign); p++ {
		slots := assign[p]
		for i := 0; i < len(slots); i++ {
			if slots[i] < 0 {
				continue
			}
			di, okI := b.devices[slots[i]]
			if !okI {
				continue
			}
			for j := i + 1; j < len(slots); j++ {
				if slots[j] < 0 {
					continue
				}
				if dj, okJ := b.devices[slots[j]]; okJ {
					cost += pairPenalty(di.Topology, dj.Topology)
				}
			}
			if i < len(baseline[p]) && slots[i] != baseline[p][i] {
				cost += moveWeight
			}
		}
	}
	for id, target := range targets {
		cost += balanceWeight * math.Abs(float64(counts[id])-target)
	}
	return cost
}
