package swiftring_test

import (
	"math"
	"reflect"
	"sort"
	"testing"
	"time"

	"prescreen.local/ps-0d8d07675f/swiftring"
)

func testClock() *swiftring.FakeClock {
	return swiftring.NewFakeClock(time.Date(2026, 1, 2, 3, 4, 5, 0, time.UTC))
}

func newTestBuilder(t *testing.T, power int, replicas float64, cooldown time.Duration, fc *swiftring.FakeClock) *swiftring.Builder {
	t.Helper()
	var opts []swiftring.BuilderOption
	if fc != nil {
		opts = append(opts, swiftring.WithClock(fc.Clock()))
	}
	b, err := swiftring.NewBuilder(power, replicas, cooldown, opts...)
	if err != nil {
		t.Fatalf("NewBuilder(%d, %v, %s): %v", power, replicas, cooldown, err)
	}
	return b
}

// addGrid builds a uniform topology grid: regions x zones x servers x disks.
func addGrid(b *swiftring.Builder, regions, zones, servers, disks []string, weight float64) []*swiftring.Device {
	var added []*swiftring.Device
	for _, region := range regions {
		for _, zone := range zones {
			for _, server := range servers {
				for _, disk := range disks {
					added = append(added, b.AddDevice(region, zone, server, disk, weight))
				}
			}
		}
	}
	return added
}

func idMap(devices []swiftring.Device) map[int]swiftring.Device {
	m := make(map[int]swiftring.Device, len(devices))
	for _, d := range devices {
		m[d.ID] = d
	}
	return m
}

func assertPartitionInvariants(t *testing.T, ring *swiftring.Ring) {
	t.Helper()
	known := idMap(ring.Devices())
	matrix := ring.Replica2Part2DevID()
	for p := 0; p < ring.PartitionCount(); p++ {
		seen := make(map[int]bool)
		for row := range matrix {
			id := matrix[row][p]
			if id < 0 {
				continue
			}
			if _, ok := known[id]; !ok {
				t.Fatalf("partition %d row %d references unknown device %d", p, row, id)
			}
			if seen[id] {
				t.Fatalf("partition %d lists device %d twice", p, id)
			}
			seen[id] = true
		}
		nodes := ring.GetNodes(p)
		if len(nodes) != len(seen) {
			t.Fatalf("partition %d GetNodes returned %d nodes, matrix has %d", p, len(nodes), len(seen))
		}
	}
}

// replayCooldown independently re-checks the lock rule from the black-box log.
func replayCooldown(t *testing.T, b *swiftring.Builder, cooldown time.Duration) {
	t.Helper()
	log := b.MoveLog()
	lastAt := make(map[int]time.Time)
	roundPartition := make(map[int]map[int]bool)
	violations := 0
	for _, event := range log {
		if roundPartition[event.Round] == nil {
			roundPartition[event.Round] = make(map[int]bool)
		}
		if roundPartition[event.Round][event.Partition] {
			t.Errorf("cooldown replay: partition %d migrated twice in round %d", event.Partition, event.Round)
			violations++
		}
		roundPartition[event.Round][event.Partition] = true
		if previous, ok := lastAt[event.Partition]; ok && !event.Forced && cooldown > 0 {
			if gap := event.At.Sub(previous); gap < cooldown {
				t.Errorf("cooldown replay: partition %d moved after %s (< %s) at round %d",
					event.Partition, gap, cooldown, event.Round)
				violations++
			}
		}
		lastAt[event.Partition] = event.At
	}
	if audit := b.AuditCooldown(); !audit.OK {
		for _, v := range audit.Violations {
			t.Errorf("AuditCooldown violation: p=%d round=%d reason=%s gap=%s",
				v.Partition, v.Round, v.Reason, v.Gap)
		}
		violations += len(audit.Violations)
	}
	if violations > 0 {
		t.Fatalf("cooldown invariant broken with %d violations", violations)
	}
}

func deviceActual(t *testing.T, ring *swiftring.Ring, id int) int {
	t.Helper()
	return ring.DeviceSlotCount(id)
}

func TestIntegerReplicaPlacementBalanceAndDispersion(t *testing.T) {
	fc := testClock()
	b := newTestBuilder(t, 8, 3, time.Hour, fc)
	devs := addGrid(b,
		[]string{"r1", "r2", "r3"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 100)
	if len(devs) != 24 {
		t.Fatalf("expected 24 devices, got %d", len(devs))
	}

	ring, report, err := b.Rebalance()
	if err != nil {
		t.Fatalf("initial Rebalance: %v", err)
	}
	if !report.Initial {
		t.Fatal("first Rebalance must be reported as initial")
	}
	if ring.PartitionCount() != 256 || ring.ReplicaRows() != 3 {
		t.Fatalf("unexpected ring shape: partitions=%d rows=%d", ring.PartitionCount(), ring.ReplicaRows())
	}
	assertPartitionInvariants(t, ring)

	balance := ring.BalanceReport()
	dispersion := ring.DispersionReport()
	t.Logf("integer R=3: maxOverload=%.6f maxAbsDev=%d meanRel=%.6f",
		balance.MaxOverload, balance.MaxAbsDeviation, balance.MeanAbsRelativeDeviation)
	t.Logf("integer R=3 dispersion: pairs=%d region=%d zone=%d server=%d device=%d conflictRate=%.6f",
		dispersion.PairCount, dispersion.RegionDomainPairs, dispersion.ZoneDomainPairs,
		dispersion.ServerDomainPairs, dispersion.DeviceDomainPairs, dispersion.ConflictRate)

	if balance.MaxOverload > 0.01 {
		t.Errorf("max overload %.4f exceeds 1%%", balance.MaxOverload)
	}
	if balance.MaxAbsDeviation > 1 {
		t.Errorf("max absolute target deviation %d slots exceeds 1", balance.MaxAbsDeviation)
	}
	if balance.NonPlaceableSlots != 0 {
		t.Errorf("initial ring has %d slots on non-placeable devices", balance.NonPlaceableSlots)
	}
	for _, db := range balance.Devices {
		if db.Actual != 32 {
			t.Errorf("device %d actual=%d want 32 (weight-proportional target)", db.DeviceID, db.Actual)
		}
	}
	if dispersion.DeviceDomainPairs != 0 || dispersion.RegionDomainPairs != 0 {
		t.Errorf("expected zero device/region conflicts, got device=%d region=%d",
			dispersion.DeviceDomainPairs, dispersion.RegionDomainPairs)
	}
	if dispersion.ConflictRate != 0 || dispersion.ConflictPartitions != 0 {
		t.Errorf("expected 0%% conflict rate, got rate=%.6f partitions=%d",
			dispersion.ConflictRate, dispersion.ConflictPartitions)
	}
	if !ring.MeetsDispersionTarget(0.001) {
		t.Error("ring does not meet dispersion target")
	}

	// The returned matrix must be a defensive copy.
	matrix := ring.Replica2Part2DevID()
	matrix[0][0] = -1
	if ring.GetNodeIDs(0)[0] < 0 {
		t.Fatal("mutating the returned matrix altered the ring snapshot")
	}
}

func TestFractionalReplicaCount(t *testing.T) {
	fc := testClock()
	b := newTestBuilder(t, 7, 2.5, 0, fc) // 128 partitions, half carry 3 replicas
	addGrid(b,
		[]string{"r1", "r2", "r3"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 100)

	ring, _, err := b.Rebalance()
	if err != nil {
		t.Fatalf("Rebalance R=2.5: %v", err)
	}
	if ring.ReplicaCount() != 2.5 || ring.ReplicaRows() != 3 {
		t.Fatalf("unexpected replica spec: count=%v rows=%d", ring.ReplicaCount(), ring.ReplicaRows())
	}
	extra := ring.ExtraReplicas()
	if len(extra) != 64 {
		t.Fatalf("expected 64 fractional-tail partitions, got %d", len(extra))
	}
	if ring.BalanceReport().ReplicaSlots != 320 {
		t.Fatalf("expected 128*2.5=320 slots, got %d", ring.BalanceReport().ReplicaSlots)
	}
	for p := 0; p < ring.PartitionCount(); p++ {
		ids := ring.GetNodeIDs(p)
		want := 2
		if extra[p] {
			want = 3
		}
		if len(ids) != want {
			t.Fatalf("partition %d has %d nodes, want %d", p, len(ids), want)
		}
	}
	assertPartitionInvariants(t, ring)
	balance := ring.BalanceReport()
	dispersion := ring.DispersionReport()
	t.Logf("R=2.5: maxOverload=%.6f maxAbsDev=%d conflictRate=%.6f",
		balance.MaxOverload, balance.MaxAbsDeviation, dispersion.ConflictRate)
	if balance.MaxOverload > 0.15 {
		t.Errorf("fractional ring overload %.4f too high", balance.MaxOverload)
	}
	if balance.MaxAbsDeviation > 2 {
		t.Errorf("fractional max abs deviation %d too high", balance.MaxAbsDeviation)
	}
	if dispersion.DeviceDomainPairs != 0 || dispersion.ConflictRate != 0 {
		t.Errorf("fractional ring conflicts: device=%d rate=%.4f",
			dispersion.DeviceDomainPairs, dispersion.ConflictRate)
	}

	// A non-half fraction rounds the deterministic extra set.
	b2 := newTestBuilder(t, 8, 2.3, 0, testClock())
	addGrid(b2,
		[]string{"r1", "r2", "r3"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 100)
	ring2, _, err := b2.Rebalance()
	if err != nil {
		t.Fatalf("Rebalance R=2.3: %v", err)
	}
	wantSlots := 256*2 + int(roundFloat(0.3*256))
	if ring2.BalanceReport().ReplicaSlots != wantSlots {
		t.Fatalf("R=2.3 slots=%d want %d", ring2.BalanceReport().ReplicaSlots, wantSlots)
	}
}

func roundFloat(v float64) float64 {
	if v >= 0 {
		return float64(int64(v + 0.5))
	}
	return float64(int64(v - 0.5))
}

// TestScaleUpDownCooldownConvergence drives a multi-Region/Zone scale-up and
// scale-down timeline with a fake clock and verifies the cooldown lock, the
// removal exception, zero audit violations and final convergence.
func TestScaleUpDownCooldownConvergence(t *testing.T) {
	fc := testClock()
	cooldown := time.Hour
	b := newTestBuilder(t, 9, 3, cooldown, fc) // 512 partitions

	initial := addGrid(b,
		[]string{"r1", "r2", "r3"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 100)
	if len(initial) != 24 {
		t.Fatalf("initial grid size = %d", len(initial))
	}
	ring0, _, err := b.Rebalance()
	if err != nil {
		t.Fatalf("initial rebalance: %v", err)
	}
	if ring0.OverloadRate() > 0.01 || ring0.DispersionReport().ConflictRate != 0 {
		t.Fatalf("baseline not healthy: overload=%v conflict=%v",
			ring0.OverloadRate(), ring0.DispersionReport().ConflictRate)
	}
	replayCooldown(t, b, cooldown)

	// Scale UP: add a fourth region with larger-capacity (weight 150) disks.
	up := addGrid(b,
		[]string{"r4"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 150)
	if len(up) != 8 {
		t.Fatalf("scale-up grid size = %d", len(up))
	}
	_, repA, err := b.Rebalance()
	if err != nil {
		t.Fatalf("scale-up rebalance: %v", err)
	}
	t.Logf("scale-up wave: moved=%d slots=%d forced=%d overloadAfter=%.5f conflict=%.5f",
		repA.MovedPartitions, repA.MigrationSlots, repA.ForcedPartitions,
		repA.OverloadAfter, repA.ConflictRateAfter)
	if repA.MovedPartitions == 0 {
		t.Fatal("scale-up should migrate partitions onto the new capacity")
	}
	if repA.OverloadAfter > 0.05 || repA.ConflictRateAfter != 0 {
		t.Fatalf("scale-up wave not converged: overload=%.4f conflict=%.4f",
			repA.OverloadAfter, repA.ConflictRateAfter)
	}
	replayCooldown(t, b, cooldown)

	// Immediate second rebalance at the same clock must be fully locked.
	_, repB, err := b.Rebalance()
	if err != nil {
		t.Fatalf("locked rebalance: %v", err)
	}
	if repB.MovedPartitions != 0 {
		t.Fatalf("cooldown lock failed: immediate rebalance moved %d partitions", repB.MovedPartitions)
	}
	if repB.LockedPartitions != b.PartitionCount() {
		t.Fatalf("expected all %d partitions locked, got locked=%d eligible=%d",
			b.PartitionCount(), repB.LockedPartitions, repB.EligiblePartitions)
	}
	replayCooldown(t, b, cooldown)

	// Advance only 30 minutes (inside the 1h cooldown) and scale DOWN by
	// removing one zone in r1 and one zone in r4 (8 disks total).
	fc.Advance(30 * time.Minute)
	removed := []*swiftring.Device{
		initial[0], initial[1], initial[2], initial[3], // r1/z1 (4 disks)
		up[0], up[1], up[2], up[3], // r4/z1 (4 high-weight disks)
	}
	removedIDs := make(map[int]bool, len(removed))
	for _, d := range removed {
		removedIDs[d.ID] = true
		if err := b.RemoveDevice(d.ID); err != nil {
			t.Fatalf("RemoveDevice(%d): %v", d.ID, err)
		}
	}

	ringC, repC, err := b.Rebalance()
	if err != nil {
		t.Fatalf("scale-down forced rebalance: %v", err)
	}
	t.Logf("scale-down wave: moved=%d slots=%d forced=%d locked=%d overloadAfter=%.5f conflict=%.5f",
		repC.MovedPartitions, repC.MigrationSlots, repC.ForcedPartitions,
		repC.LockedPartitions, repC.OverloadAfter, repC.ConflictRateAfter)
	if repC.ForcedPartitions == 0 {
		t.Fatal("removing devices should force-migrate referencing partitions")
	}
	if repC.MovedPartitions < repC.ForcedPartitions {
		t.Fatal("every forced partition must be migrated")
	}
	for p := 0; p < ringC.PartitionCount(); p++ {
		for _, id := range ringC.GetNodeIDs(p) {
			if removedIDs[id] {
				t.Fatalf("ring after removal still references removed device %d at partition %d", id, p)
			}
		}
	}
	replayCooldown(t, b, cooldown)

	// Immediate rebalance after the removal wave must again be locked.
	_, repD, err := b.Rebalance()
	if err != nil {
		t.Fatalf("post-removal locked rebalance: %v", err)
	}
	if repD.MovedPartitions != 0 {
		t.Fatalf("post-removal immediate rebalance moved %d partitions", repD.MovedPartitions)
	}
	replayCooldown(t, b, cooldown)

	// Multiple incremental waves with the clock advanced past cooldown.
	var finalRing *swiftring.Ring
	for wave := 0; wave < 5; wave++ {
		fc.Advance(2 * time.Hour)
		ring, rep, err := b.Rebalance()
		if err != nil {
			t.Fatalf("convergence wave %d: %v", wave+1, err)
		}
		t.Logf("convergence wave %d: moved=%d slots=%d overload=%.6f conflict=%.6f nonPlaceable=%d",
			wave+1, rep.MovedPartitions, rep.MigrationSlots,
			rep.OverloadAfter, rep.ConflictRateAfter, rep.BalanceAfter.NonPlaceableSlots)
		replayCooldown(t, b, cooldown)
		finalRing = ring
	}

	audit := b.AuditCooldown()
	if !audit.OK || len(audit.Violations) != 0 {
		t.Fatalf("cooldown audit found %d violations", len(audit.Violations))
	}
	health := finalRing.Health()
	t.Logf("FINAL after scale up/down: devices=%d slots=%d maxOverload=%.6f maxAbsDev=%d "+
		"regionPairs=%d zonePairs=%d devicePairs=%d conflictRate=%.6f",
		len(finalRing.AliveDevices()), health.Balance.ReplicaSlots, health.Overload,
		health.Balance.MaxAbsDeviation, health.Dispersion.RegionDomainPairs,
		health.Dispersion.ZoneDomainPairs, health.Dispersion.DeviceDomainPairs,
		health.ConflictRate)

	if health.Dispersion.DeviceDomainPairs != 0 {
		t.Error("final ring has duplicate-device replicas")
	}
	if health.ConflictRate != 0 {
		t.Errorf("final conflict rate %.6f is not 0", health.ConflictRate)
	}
	if health.Overload > 0.02 {
		t.Errorf("final overload %.4f exceeds 2%% convergence target", health.Overload)
	}
	if health.Balance.NonPlaceableSlots != 0 {
		t.Errorf("final ring has %d slots on non-placeable devices", health.Balance.NonPlaceableSlots)
	}
	// Removed devices must stay out of the published lookup.
	for _, d := range finalRing.AliveDevices() {
		if removedIDs[d.ID] {
			t.Errorf("removed device %d still listed as alive", d.ID)
		}
	}
}

func TestDrainWeightZeroMigratesAndRespectsCooldown(t *testing.T) {
	fc := testClock()
	b := newTestBuilder(t, 8, 3, time.Hour, fc) // 256 partitions, 4 regions x 8 disks
	devs := addGrid(b,
		[]string{"r1", "r2", "r3", "r4"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 100)
	ring0, _, err := b.Rebalance()
	if err != nil {
		t.Fatalf("initial: %v", err)
	}
	drainedID := devs[0].ID
	if actual := deviceActual(t, ring0, drainedID); actual != 24 {
		t.Fatalf("pre-drain device %d actual=%d want 24", drainedID, actual)
	}

	if err := b.SetWeight(drainedID, 0); err != nil {
		t.Fatalf("SetWeight(0): %v", err)
	}
	ring1, rep1, err := b.Rebalance()
	if err != nil {
		t.Fatalf("drain rebalance: %v", err)
	}
	t.Logf("drain wave: moved=%d slots=%d overload=%.5f conflict=%.5f",
		rep1.MovedPartitions, rep1.MigrationSlots, rep1.OverloadAfter, rep1.ConflictRateAfter)
	if rep1.MovedPartitions == 0 {
		t.Fatal("drained device data must be migrated")
	}
	if actual := deviceActual(t, ring1, drainedID); actual != 0 {
		t.Fatalf("drained device still holds %d slots after wave", actual)
	}
	replayCooldown(t, b, time.Hour)

	_, rep2, err := b.Rebalance()
	if err != nil {
		t.Fatalf("immediate post-drain rebalance: %v", err)
	}
	if rep2.MovedPartitions != 0 {
		t.Fatalf("cooldown did not block immediate drain rebalance: %d moved", rep2.MovedPartitions)
	}

	for wave := 0; wave < 3; wave++ {
		fc.Advance(2 * time.Hour)
		ring, _, err := b.Rebalance()
		if err != nil {
			t.Fatalf("drain convergence wave %d: %v", wave+1, err)
		}
		replayCooldown(t, b, time.Hour)
		if wave == 2 {
			if actual := deviceActual(t, ring, drainedID); actual != 0 {
				t.Fatalf("drained device holds %d slots after convergence", actual)
			}
			if ring.DispersionReport().ConflictRate != 0 {
				t.Errorf("drain convergence conflict rate=%.4f", ring.DispersionReport().ConflictRate)
			}
			if ring.OverloadRate() > 0.03 {
				t.Errorf("drain convergence overload=%.4f exceeds 3%%", ring.OverloadRate())
			}
		}
	}
}

func TestHandoffIteratorCoverageNoDuplicatesAndDeterministic(t *testing.T) {
	b := newTestBuilder(t, 8, 3, 0, testClock())
	addGrid(b,
		[]string{"r1", "r2", "r3"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 100)
	ring, _, err := b.Rebalance()
	if err != nil {
		t.Fatalf("Rebalance: %v", err)
	}

	alive := ring.AliveDevices()
	aliveIDs := make(map[int]bool, len(alive))
	for _, d := range alive {
		aliveIDs[d.ID] = true
	}
	if len(aliveIDs) != 24 {
		t.Fatalf("alive devices = %d want 24", len(aliveIDs))
	}

	for p := 0; p < ring.PartitionCount(); p++ {
		primaries := ring.GetNodes(p)
		if len(primaries) != 3 {
			t.Fatalf("partition %d primaries=%d want 3", p, len(primaries))
		}
		primaryIDs := make(map[int]bool, 3)
		for _, d := range primaries {
			if primaryIDs[d.ID] {
				t.Fatalf("partition %d duplicate primary %d", p, d.ID)
			}
			primaryIDs[d.ID] = true
		}

		it := ring.GetMoreNodes(p)
		more := it.Collect()
		seenMore := make(map[int]bool, len(more))
		for _, d := range more {
			if seenMore[d.ID] {
				t.Fatalf("partition %d handoff iterator duplicated device %d", p, d.ID)
			}
			seenMore[d.ID] = true
			if primaryIDs[d.ID] {
				t.Fatalf("partition %d handoff yielded primary device %d", p, d.ID)
			}
			if !aliveIDs[d.ID] {
				t.Fatalf("partition %d handoff yielded non-alive device %d", p, d.ID)
			}
		}

		chain := ring.GetHandoffChain(p)
		chainSeen := make(map[int]bool, len(chain))
		for _, d := range chain {
			if chainSeen[d.ID] {
				t.Fatalf("partition %d full chain duplicates device %d", p, d.ID)
			}
			chainSeen[d.ID] = true
		}
		if len(chain) != len(aliveIDs) {
			t.Fatalf("partition %d chain covers %d devices, want all %d alive",
				p, len(chain), len(aliveIDs))
		}
		for id := range aliveIDs {
			if !chainSeen[id] {
				t.Fatalf("partition %d chain misses alive device %d", p, id)
			}
		}

		// Deterministic ordering across independent iterators.
		seq1 := handoffIDSequence(ring, p)
		seq2 := handoffIDSequence(ring, p)
		if !reflect.DeepEqual(seq1, seq2) {
			t.Fatalf("partition %d handoff order non-deterministic:\n%v\n%v", p, seq1, seq2)
		}

		// Manual Next loop matches Collect.
		manual := 0
		for it := ring.GetMoreNodes(p); it.Next(); {
			manual++
		}
		if manual != len(more) {
			t.Fatalf("partition %d manual iteration count %d != Collect %d", p, manual, len(more))
		}
	}

	limited := ring.GetMoreNodes(0, swiftring.HandoffLimit(5)).Collect()
	if len(limited) != 5 {
		t.Fatalf("HandoffLimit(5) returned %d nodes", len(limited))
	}
	if ring.GetNodes(99999) != nil {
		t.Fatal("out-of-range GetNodes must return nil")
	}
}

func handoffIDSequence(ring *swiftring.Ring, partition int) []int {
	nodes := ring.GetMoreNodes(partition).Collect()
	ids := make([]int, 0, len(nodes))
	for _, d := range nodes {
		ids = append(ids, d.ID)
	}
	return ids
}

func TestConflictFreeHandoffFiltersDomains(t *testing.T) {
	b := newTestBuilder(t, 7, 3, 0, testClock()) // 128 partitions, 4 regions
	addGrid(b,
		[]string{"r1", "r2", "r3", "r4"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 100)
	ring, _, err := b.Rebalance()
	if err != nil {
		t.Fatalf("Rebalance: %v", err)
	}
	if ring.DispersionReport().ConflictRate != 0 {
		t.Fatal("test cluster should have zero region conflicts")
	}
	p := 0
	primaries := ring.GetNodes(p)
	if len(primaries) != 3 {
		t.Fatalf("primaries=%d", len(primaries))
	}
	primaryRegions := map[string]bool{}
	primaryZones := map[string]bool{}
	for _, d := range primaries {
		primaryRegions[d.Topology.Region] = true
		primaryZones[d.Topology.ZoneKey()] = true
	}
	if len(primaryRegions) != 3 {
		t.Fatalf("primaries not spread across 3 regions: %v", primaryRegions)
	}

	// Strict Region policy: only the single unrepresented region can contribute,
	// and greedy diversity yields at most one node from it.
	regionFree := ring.GetMoreNodes(p, swiftring.HandoffConflictFree(swiftring.DomainRegion)).Collect()
	if len(regionFree) != 1 {
		t.Fatalf("DomainRegion conflict-free handoffs = %d, want 1: %+v", len(regionFree), regionFree)
	}
	omittedRegion := ""
	for _, d := range ring.AliveDevices() {
		if !primaryRegions[d.Topology.Region] {
			omittedRegion = d.Topology.Region
			break
		}
	}
	if regionFree[0].Topology.Region != omittedRegion {
		t.Fatalf("region-filtered handoff region=%s want omitted=%s",
			regionFree[0].Topology.Region, omittedRegion)
	}

	// Zone policy: one backup per unused zone; all selected zone keys distinct.
	zoneFree := ring.GetMoreNodes(p, swiftring.HandoffConflictFree(swiftring.DomainZone)).Collect()
	zoneKeys := map[string]bool{}
	for _, d := range primaries {
		zoneKeys[d.Topology.ZoneKey()] = true
	}
	for _, d := range zoneFree {
		if zoneKeys[d.Topology.ZoneKey()] {
			t.Fatalf("zone-conflict handoff %s shares zone with selected node", d)
		}
		zoneKeys[d.Topology.ZoneKey()] = true
	}
	if len(zoneFree) != 5 {
		t.Fatalf("DomainZone conflict-free handoffs = %d, want 5 (8 zones - 3 primary zones)", len(zoneFree))
	}

	// Deterministic.
	seq1 := ring.GetMoreNodes(p, swiftring.HandoffConflictFree(swiftring.DomainZone)).Collect()
	seq2 := ring.GetMoreNodes(p, swiftring.HandoffConflictFree(swiftring.DomainZone)).Collect()
	if !reflect.DeepEqual(seq1, seq2) {
		t.Fatal("conflict-free handoff order not deterministic")
	}

	// Convenience API agrees with the iterator.
	conv := ring.GetConflictFreeHandoffs(p, swiftring.DomainZone, 2)
	if len(conv) != 2 || conv[0].ID != zoneFree[0].ID || conv[1].ID != zoneFree[1].ID {
		t.Fatalf("GetConflictFreeHandoffs mismatch: %+v vs %+v", conv, zoneFree[:2])
	}
}

func TestHierarchySpreadWhenReplicasExceedRegions(t *testing.T) {
	b := newTestBuilder(t, 7, 5, 0, testClock()) // R=5 across 3 regions
	addGrid(b,
		[]string{"r1", "r2", "r3"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1", "d2"}, 100)
	ring, _, err := b.Rebalance()
	if err != nil {
		t.Fatalf("Rebalance R=5: %v", err)
	}
	report := ring.DispersionReport()
	t.Logf("R=5/3 regions dispersion: pairs=%d region=%d zone=%d server=%d device=%d",
		report.PairCount, report.RegionDomainPairs, report.ZoneDomainPairs,
		report.ServerDomainPairs, report.DeviceDomainPairs)

	if report.DeviceDomainPairs != 0 {
		t.Fatal("duplicate device replicas detected")
	}
	if report.ServerDomainPairs != 0 || report.ZoneDomainPairs != 0 {
		t.Errorf("same-region extra replicas must spread across zones/servers: zone=%d server=%d",
			report.ZoneDomainPairs, report.ServerDomainPairs)
	}
	// 5 replicas over 3 regions are optimally distributed 2/2/1, yielding exactly
	// two same-region pairs per partition (the theoretical minimum).
	if want := 2 * ring.PartitionCount(); report.RegionDomainPairs != want {
		t.Errorf("region pairs=%d want theoretical minimum %d", report.RegionDomainPairs, want)
	}
	assertPartitionInvariants(t, ring)
}

func TestConfigurationValidationAndDeterminism(t *testing.T) {
	if _, err := swiftring.NewBuilder(33, 3, time.Hour); err == nil {
		t.Error("partPower=33 must fail")
	}
	if _, err := swiftring.NewBuilder(8, 0.5, time.Hour); err == nil {
		t.Error("replicaCount<1 must fail")
	}
	if _, err := swiftring.NewBuilder(8, 3, -time.Hour); err == nil {
		t.Error("negative minPartHours must fail")
	}
	if _, err := swiftring.NewBuilder(8, math.NaN(), time.Hour); err == nil {
		t.Error("NaN replica count must fail")
	}

	b := newTestBuilder(t, 4, 3, time.Hour, testClock())
	if _, err := b.AddDeviceWithID(1, "r1", "z1", "s1", "d1", 10); err != nil {
		t.Fatalf("AddDeviceWithID: %v", err)
	}
	if _, err := b.AddDeviceWithID(1, "r1", "z1", "s1", "d2", 10); err == nil {
		t.Error("duplicate device id must fail")
	}
	if err := b.RemoveDevice(999); err == nil {
		t.Error("RemoveDevice missing must fail")
	}
	if err := b.SetWeight(1, -1); err == nil {
		t.Error("negative weight must fail")
	}
	if err := b.RemoveDevice(1); err != nil {
		t.Fatalf("RemoveDevice: %v", err)
	}
	if err := b.SetWeight(1, 20); err == nil {
		t.Error("SetWeight on removed device must fail")
	}

	// Determinism: identical builder histories yield identical matrices and
	// handoff sequences.
	build := func() *swiftring.Ring {
		fc := testClock()
		bd := newTestBuilder(t, 7, 3, time.Hour, fc)
		addGrid(bd, []string{"r1", "r2", "r3"}, []string{"z1", "z2"},
			[]string{"s1", "s2"}, []string{"d1", "d2"}, 100)
		if _, _, err := bd.Rebalance(); err != nil {
			t.Fatalf("determinism initial rebalance: %v", err)
		}
		addGrid(bd, []string{"r4"}, []string{"z1"}, []string{"s1"}, []string{"d1"}, 200)
		fc.Advance(90 * time.Minute)
		if _, _, err := bd.Rebalance(); err != nil {
			t.Fatalf("determinism rebalance: %v", err)
		}
		return bd.Ring()
	}
	r1 := build()
	r2 := build()
	if !reflect.DeepEqual(r1.Replica2Part2DevID(), r2.Replica2Part2DevID()) {
		t.Fatal("identical histories produced different matrices")
	}
	for p := 0; p < r1.PartitionCount(); p += 17 {
		if !reflect.DeepEqual(handoffIDSequence(r1, p), handoffIDSequence(r2, p)) {
			t.Fatalf("handoff order differs at partition %d", p)
		}
	}

	// Fresh audit is clean.
	fresh := newTestBuilder(t, 4, 3, time.Hour, testClock())
	if audit := fresh.AuditCooldown(); !audit.OK || audit.EventCount != 0 {
		t.Fatalf("fresh audit should be clean and empty: %+v", audit)
	}
}

func TestDeviceSnapshotOrdering(t *testing.T) {
	b := newTestBuilder(t, 4, 3, 0, testClock())
	b.AddDevice("r", "z", "s", "d3", 1)
	b.AddDevice("r", "z", "s", "d1", 1)
	b.AddDevice("r", "z", "s", "d2", 1)
	devs := b.Devices()
	ids := make([]int, 0, len(devs))
	for _, d := range devs {
		ids = append(ids, d.ID)
	}
	if !sort.IntsAreSorted(ids) {
		t.Fatalf("Devices() not sorted by id: %v", ids)
	}
}

// TestHandoffChainIncludesDrainingDevices verifies that weight-zero draining
// devices remain alive members of the deterministic full handoff chain and
// are enumerated exactly once together with every other alive device.
func TestHandoffChainIncludesDrainingDevices(t *testing.T) {
	fc := testClock()
	b := newTestBuilder(t, 7, 3, time.Hour, fc)
	devs := addGrid(b,
		[]string{"r1", "r2", "r3"},
		[]string{"z1", "z2"},
		[]string{"s1", "s2"},
		[]string{"d1"}, 100) // 12 devices
	if len(devs) != 12 {
		t.Fatalf("devices=%d want 12", len(devs))
	}
	ring, _, err := b.Rebalance()
	if err != nil {
		t.Fatalf("initial: %v", err)
	}
	drainID := devs[0].ID
	if err := b.SetWeight(drainID, 0); err != nil {
		t.Fatalf("drain: %v", err)
	}
	if _, _, err := b.Rebalance(); err != nil {
		t.Fatalf("drain rebalance: %v", err)
	}
	fc.Advance(2 * time.Hour)
	ring, _, err = b.Rebalance()
	if err != nil {
		t.Fatalf("convergence rebalance: %v", err)
	}
	if ring.DeviceSlotCount(drainID) != 0 {
		t.Fatalf("drained device still has %d slots", ring.DeviceSlotCount(drainID))
	}
	aliveCount := len(ring.AliveDevices())
	for p := 0; p < ring.PartitionCount(); p += 37 {
		chain := ring.GetHandoffChain(p)
		counts := make(map[int]int, len(chain))
		for _, d := range chain {
			counts[d.ID]++
		}
		if len(chain) != aliveCount {
			t.Fatalf("partition %d chain length=%d want alive=%d", p, len(chain), aliveCount)
		}
		for id, n := range counts {
			if n != 1 {
				t.Fatalf("partition %d device %d appears %d times in chain", p, id, n)
			}
		}
		if counts[drainID] != 1 {
			t.Fatalf("partition %d draining device %d missing from chain", p, drainID)
		}
	}
}
