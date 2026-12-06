package swiftring

import (
	"math"
	"sort"
	"time"
)

// Ring is an immutable published lookup snapshot. Its compact matrix is
// Replica2Part2DevID[replica][partition]; a value of -1 marks the unused tail
// row slot of a fractional replica count.
type Ring struct {
	partPower      int
	partitionCount int
	replicaCount   float64
	baseReplicas   int
	rowCount       int
	extraParts     map[int]bool
	minPartHours   time.Duration

	matrix [][]int

	devices   map[int]Device
	deviceIDs []int

	createdAt time.Time
	round     int
}

// PartPower returns the exponent; the ring contains 2^PartPower partitions.
func (r *Ring) PartPower() int { return r.partPower }

// PartitionCount returns 2^partPower.
func (r *Ring) PartitionCount() int { return r.partitionCount }

// ReplicaCount returns the configured (possibly fractional) replica count.
func (r *Ring) ReplicaCount() float64 { return r.replicaCount }

// ReplicaRows returns the number of matrix rows, i.e. ceil(ReplicaCount).
func (r *Ring) ReplicaRows() int { return r.rowCount }

// MinPartHours returns the cooldown duration baked into this ring's builder.
func (r *Ring) MinPartHours() time.Duration { return r.minPartHours }

// CreatedAt returns the clock time at which this snapshot was published.
func (r *Ring) CreatedAt() time.Time { return r.createdAt }

// Round returns the builder rebalance round that produced this snapshot.
func (r *Ring) Round() int { return r.round }

// Replica2Part2DevID returns a deep copy of the
// replica2part2dev_id[replica][partition] matrix.
func (r *Ring) Replica2Part2DevID() [][]int {
	out := make([][]int, len(r.matrix))
	for row := range r.matrix {
		out[row] = append([]int(nil), r.matrix[row]...)
	}
	return out
}

// ExtraReplicas returns the deterministic set of partitions that carry the
// fractional extra replica row. For integer replica counts the set is empty.
func (r *Ring) ExtraReplicas() map[int]bool {
	out := make(map[int]bool, len(r.extraParts))
	for p := range r.extraParts {
		out[p] = true
	}
	return out
}

// Device returns the device snapshot with the given id.
func (r *Ring) Device(id int) (Device, bool) {
	d, ok := r.devices[id]
	return d, ok
}

// Devices returns all device snapshots known to this ring, sorted by id.
func (r *Ring) Devices() []Device {
	out := make([]Device, 0, len(r.deviceIDs))
	for _, id := range r.deviceIDs {
		out = append(out, r.devices[id])
	}
	return out
}

// AliveDevices returns all devices whose state is not DeviceRemoved, sorted by
// id. Draining (weight-zero) devices remain alive for handoff enumeration.
func (r *Ring) AliveDevices() []Device {
	out := make([]Device, 0, len(r.deviceIDs))
	for _, id := range r.deviceIDs {
		d := r.devices[id]
		if d.Alive() {
			out = append(out, d)
		}
	}
	return out
}

// PlaceableDevices returns active devices with positive weight, sorted by id.
func (r *Ring) PlaceableDevices() []Device {
	out := make([]Device, 0, len(r.deviceIDs))
	for _, id := range r.deviceIDs {
		d := r.devices[id]
		if d.Placeable() {
			out = append(out, d)
		}
	}
	return out
}

// GetNodeIDs returns the primary replica device ids for partition, in matrix
// row order. The fractional tail row is omitted for partitions that do not
// carry it. Out-of-range partitions return nil.
func (r *Ring) GetNodeIDs(partition int) []int {
	if partition < 0 || partition >= r.partitionCount {
		return nil
	}
	ids := make([]int, 0, r.rowCount)
	for row := 0; row < r.rowCount; row++ {
		if id := r.matrix[row][partition]; id >= 0 {
			ids = append(ids, id)
		}
	}
	return ids
}

// GetNodes returns the primary replica devices for partition in deterministic
// matrix row order.
func (r *Ring) GetNodes(partition int) []Device {
	ids := r.GetNodeIDs(partition)
	if ids == nil {
		return nil
	}
	nodes := make([]Device, 0, len(ids))
	for _, id := range ids {
		if d, ok := r.devices[id]; ok {
			nodes = append(nodes, d)
		}
	}
	return nodes
}

// DeviceSlotCount returns how many matrix slots reference the device (its
// assigned partition count across all replica rows).
func (r *Ring) DeviceSlotCount(id int) int {
	count := 0
	for _, row := range r.matrix {
		for _, assigned := range row {
			if assigned == id {
				count++
			}
		}
	}
	return count
}

// DeviceBalance is the weight-proportional target versus actual partition
// count for one device.
type DeviceBalance struct {
	DeviceID          int
	Name              string
	Topology          Topology
	Weight            float64
	Target            float64
	Actual            int
	RelativeDeviation float64
	Overload          float64
}

// BalanceReport quantifies how closely assigned slot counts match the
// weight-proportional targets.
type BalanceReport struct {
	PartitionCount           int
	ReplicaSlots             int
	TotalWeight              float64
	Devices                  []DeviceBalance
	MaxOverload              float64
	MaxAbsDeviation          int
	MeanAbsRelativeDeviation float64
	NonPlaceableSlots        int
}

// slotCounts counts matrix references per device and the total filled slots.
func (r *Ring) slotCounts() (map[int]int, int) {
	counts := make(map[int]int)
	total := 0
	for _, row := range r.matrix {
		for _, id := range row {
			if id >= 0 {
				counts[id]++
				total++
			}
		}
	}
	return counts, total
}

// BalanceReport computes the weight-proportional allocation report. Targets
// are derived from the total number of replica slots and the weights of
// placeable devices. Overload for a device is max(0, (actual-target)/target).
func (r *Ring) BalanceReport() BalanceReport {
	counts, totalSlots := r.slotCounts()
	report := BalanceReport{
		PartitionCount: r.partitionCount,
		ReplicaSlots:   totalSlots,
	}
	placeable := r.PlaceableDevices()
	for _, d := range placeable {
		report.TotalWeight += d.Weight
	}

	relativeSum := 0.0
	for _, d := range placeable {
		target := 0.0
		if report.TotalWeight > 0 {
			target = float64(totalSlots) * d.Weight / report.TotalWeight
		}
		actual := counts[d.ID]
		rel := 0.0
		if target > 1e-12 {
			rel = (float64(actual) - target) / target
		}
		overload := math.Max(0, rel)
		absDev := int(math.Round(math.Abs(float64(actual) - target)))
		report.Devices = append(report.Devices, DeviceBalance{
			DeviceID:          d.ID,
			Name:              d.Name,
			Topology:          d.Topology,
			Weight:            d.Weight,
			Target:            target,
			Actual:            actual,
			RelativeDeviation: rel,
			Overload:          overload,
		})
		if overload > report.MaxOverload {
			report.MaxOverload = overload
		}
		if absDev > report.MaxAbsDeviation {
			report.MaxAbsDeviation = absDev
		}
		relativeSum += math.Abs(rel)
	}
	if len(placeable) > 0 {
		report.MeanAbsRelativeDeviation = relativeSum / float64(len(placeable))
	}

	placeableIDs := make(map[int]bool, len(placeable))
	for _, d := range placeable {
		placeableIDs[d.ID] = true
	}
	for id, count := range counts {
		if !placeableIDs[id] {
			report.NonPlaceableSlots += count
		}
	}
	sort.Slice(report.Devices, func(i, j int) bool {
		return report.Devices[i].DeviceID < report.Devices[j].DeviceID
	})
	return report
}

// OverloadRate returns the maximum per-device positive relative excess over
// its weight target (0 for a perfectly balanced ring).
func (r *Ring) OverloadRate() float64 {
	return r.BalanceReport().MaxOverload
}

// DispersionReport evaluates failure-domain spread of every partition. Pair
// counters are cumulative: a pair sharing a Server is also counted in the
// Zone and Region counters.
type DispersionReport struct {
	PartitionCount     int
	ReplicaSlots       int
	PairCount          int
	RegionDomainPairs  int
	ZoneDomainPairs    int
	ServerDomainPairs  int
	DeviceDomainPairs  int
	ConflictPartitions int
	ConflictRate       float64
	ZoneConflictRate   float64
	TargetMaxRate      float64
	TargetMet          bool
}

// DispersionReport computes the hierarchical dispersion metrics. ConflictRate
// is the fraction of replica pairs placed in the same Region domain; the
// finer-grained rates expose Zone/Server/Device collisions when R exceeds the
// number of top-level domains.
func (r *Ring) DispersionReport() DispersionReport {
	report := DispersionReport{PartitionCount: r.partitionCount}
	for partition := 0; partition < r.partitionCount; partition++ {
		ids := r.GetNodeIDs(partition)
		report.ReplicaSlots += len(ids)
		topos := make([]Topology, 0, len(ids))
		for _, id := range ids {
			if d, ok := r.devices[id]; ok {
				topos = append(topos, d.Topology)
			}
		}
		partitionConflict := false
		for i := 0; i < len(topos); i++ {
			for j := i + 1; j < len(topos); j++ {
				report.PairCount++
				switch SharedLevel(topos[i], topos[j]) {
				case DomainDevice:
					report.DeviceDomainPairs++
					fallthrough
				case DomainServer:
					report.ServerDomainPairs++
					fallthrough
				case DomainZone:
					report.ZoneDomainPairs++
					fallthrough
				case DomainRegion:
					report.RegionDomainPairs++
					partitionConflict = true
				}
			}
		}
		if partitionConflict {
			report.ConflictPartitions++
		}
	}
	if report.PairCount > 0 {
		report.ConflictRate = float64(report.RegionDomainPairs) / float64(report.PairCount)
		report.ZoneConflictRate = float64(report.ZoneDomainPairs) / float64(report.PairCount)
	}
	return report
}

// MeetsDispersionTarget reports whether ConflictRate is at most maxRate and
// there are no duplicate-device (DeviceDomainPairs) collisions.
func (r *Ring) MeetsDispersionTarget(maxRate float64) bool {
	d := r.DispersionReport()
	return d.DeviceDomainPairs == 0 && d.ConflictRate <= maxRate
}

// HealthReport bundles balance and dispersion for convergence checks.
type HealthReport struct {
	Balance      BalanceReport
	Dispersion   DispersionReport
	Overload     float64
	ConflictRate float64
}

// Health computes the combined convergence snapshot.
func (r *Ring) Health() HealthReport {
	balance := r.BalanceReport()
	dispersion := r.DispersionReport()
	return HealthReport{
		Balance:      balance,
		Dispersion:   dispersion,
		Overload:     balance.MaxOverload,
		ConflictRate: dispersion.ConflictRate,
	}
}
