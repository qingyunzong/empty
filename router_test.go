package boundedhash_test

import (
	"errors"
	"fmt"
	"math"
	"sync"
	"testing"

	boundedhash "prescreen.local/ps-517575c0b0"
)

func hotspotNodes(n int) []boundedhash.NodeConfig {
	nodes := make([]boundedhash.NodeConfig, 0, n)
	for i := 0; i < n; i++ {
		nodes = append(nodes, boundedhash.NodeConfig{
			ID:     boundedhash.NodeID(fmt.Sprintf("hot-node-%02d", i)),
			Zone:   boundedhash.Zone(fmt.Sprintf("hot-zone-%02d", i)),
			Rack:   boundedhash.Rack(fmt.Sprintf("hot-rack-%02d", i)),
			Weight: 1,
		})
	}
	return nodes
}

func acquireLeases(t *testing.T, router *boundedhash.Router, key string, total, workers int) []*boundedhash.Lease {
	t.Helper()
	if total%workers != 0 {
		t.Fatalf("total=%d must be divisible by workers=%d", total, workers)
	}
	perWorker := total / workers

	var wg sync.WaitGroup
	var mu sync.Mutex
	leases := make([]*boundedhash.Lease, 0, total)
	errCh := make(chan error, workers)

	for worker := 0; worker < workers; worker++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < perWorker; i++ {
				lease, err := router.Route(key)
				if err != nil {
					errCh <- err
					return
				}
				mu.Lock()
				leases = append(leases, lease)
				mu.Unlock()
			}
		}()
	}

	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatalf("Route(%q) failed: %v", key, err)
		}
	}
	if len(leases) != total {
		t.Fatalf("acquired %d leases, want %d", len(leases), total)
	}
	return leases
}

func releaseLeases(leases []*boundedhash.Lease) {
	for _, lease := range leases {
		lease.Release()
	}
}

func assertZeroLoad(t *testing.T, router *boundedhash.Router) {
	t.Helper()
	if got := router.TotalLoad(); got != 0 {
		t.Fatalf("total load = %d, want 0", got)
	}
	for _, node := range router.ListNodes() {
		if got := node.Load(); got != 0 {
			t.Fatalf("node %s load = %d, want 0", node.ID(), got)
		}
	}
}

func TestCapacityFormulaAndWeightedVirtualNodes(t *testing.T) {
	if got := boundedhash.CapacityForLoad(28, 1, 7, 1.25); got != 5 {
		t.Fatalf("light capacity = %d, want 5", got)
	}
	if got := boundedhash.CapacityForLoad(28, 2, 7, 1.25); got != 10 {
		t.Fatalf("medium capacity = %d, want 10", got)
	}
	if got := boundedhash.CapacityForLoad(28, 4, 7, 1.25); got != 20 {
		t.Fatalf("heavy capacity = %d, want 20", got)
	}

	configs := []boundedhash.NodeConfig{
		{ID: "light", Weight: 1},
		{ID: "medium", Weight: 2},
		{ID: "heavy", Weight: 4},
	}
	ring, err := boundedhash.BuildRing(configs, boundedhash.WithVirtualNodesPerWeight(64))
	if err != nil {
		t.Fatal(err)
	}
	if got := ring.VirtualNodeCount("light"); got != 64 {
		t.Fatalf("light vnodes = %d, want 64", got)
	}
	if got := ring.VirtualNodeCount("medium"); got != 128 {
		t.Fatalf("medium vnodes = %d, want 128", got)
	}
	if got := ring.VirtualNodeCount("heavy"); got != 256 {
		t.Fatalf("heavy vnodes = %d, want 256", got)
	}

	router, err := boundedhash.NewRouterWithNodes(configs, boundedhash.WithVirtualNodesPerWeight(64))
	if err != nil {
		t.Fatal(err)
	}
	if got := router.CapacityAt("heavy", 28); got != 20 {
		t.Fatalf("router heavy capacity = %d, want 20", got)
	}
	if _, err := router.AddNode(boundedhash.NodeConfig{ID: "light", Weight: 1}); !errors.Is(err, boundedhash.ErrNodeExists) {
		t.Fatalf("duplicate AddNode error = %v, want ErrNodeExists", err)
	}
	if _, err := boundedhash.NewRouter(boundedhash.WithLoadFactor(1)); !errors.Is(err, boundedhash.ErrInvalidConfig) {
		t.Fatalf("factor=1 error = %v, want ErrInvalidConfig", err)
	}
}

func TestHotKey100PercentBoundedOverflow(t *testing.T) {
	const nodeCount = 8
	const totalRequests = 1600
	const workers = 64
	const key = "extreme-hot-key-100pct"

	router, err := boundedhash.NewRouterWithNodes(
		hotspotNodes(nodeCount),
		boundedhash.WithLoadFactor(DefaultTestFactor),
		boundedhash.WithVirtualNodesPerWeight(256),
	)
	if err != nil {
		t.Fatal(err)
	}

	primary := router.RingSnapshot().Primary(key).ID()
	leases := acquireLeases(t, router, key, totalRequests, workers)
	t.Cleanup(func() { releaseLeases(leases) })

	if got := router.TotalLoad(); got != totalRequests {
		t.Fatalf("total in-flight load = %d, want %d", got, totalRequests)
	}

	maxLoad := int64(0)
	usedNodes := 0
	for _, node := range router.ListNodes() {
		load := node.Load()
		capacity := router.Capacity(node.ID())
		if load > capacity {
			t.Errorf("node %s load=%d exceeds dynamic cap=%d", node.ID(), load, capacity)
		}
		if load > maxLoad {
			maxLoad = load
		}
		if load > 0 {
			usedNodes++
		}
	}

	hardMax := boundedhash.CapacityForLoad(totalRequests, 1, nodeCount, DefaultTestFactor)
	if maxLoad > hardMax {
		t.Fatalf("max node load=%d exceeds formula hard bound=%d", maxLoad, hardMax)
	}
	if usedNodes < 5 {
		t.Fatalf("hot key used only %d/8 nodes: %v", usedNodes, loadMap(router))
	}
	if primaryLoad, ok := router.NodeLoad(primary); !ok || primaryLoad == totalRequests {
		t.Fatalf("primary %s carried %d requests; ordinary hash would pin all %d", primary, primaryLoad, totalRequests)
	}

	hot := router.HotKeys(totalRequests, 1)
	if len(hot) != 1 || hot[0].Key != key || hot[0].ActiveLoad != totalRequests {
		t.Fatalf("HotKeys(%d) = %+v, want one active hot key", totalRequests, hot)
	}

	releaseLeases(leases)
	assertZeroLoad(t, router)
}

func TestHotKeySpreadsAcrossEveryNode(t *testing.T) {
	const nodeCount = 8
	const totalRequests = 1024
	const workers = 32
	const factor = 1.05
	const key = "uniform-hot-key"

	router, err := boundedhash.NewRouterWithNodes(
		hotspotNodes(nodeCount),
		boundedhash.WithLoadFactor(factor),
		boundedhash.WithVirtualNodesPerWeight(256),
	)
	if err != nil {
		t.Fatal(err)
	}

	leases := acquireLeases(t, router, key, totalRequests, workers)
	defer releaseLeases(leases)

	loads := make([]int64, 0, nodeCount)
	minLoad := int64(^uint64(0) >> 1)
	maxLoad := int64(0)
	for _, node := range router.ListNodes() {
		load := node.Load()
		loads = append(loads, load)
		capacity := router.Capacity(node.ID())
		if load > capacity {
			t.Fatalf("node %s load=%d > cap=%d", node.ID(), load, capacity)
		}
		if load < minLoad {
			minLoad = load
		}
		if load > maxLoad {
			maxLoad = load
		}
	}
	if minLoad == 0 {
		t.Fatalf("expected overflow to every node, loads=%v", loads)
	}
	if maxLoad > 2*minLoad {
		t.Fatalf("hot distribution too skewed: loads=%v max=%d min=%d", loads, maxLoad, minLoad)
	}
	expectedMax := int64(math.Ceil(factor * totalRequests / nodeCount))
	if maxLoad > expectedMax {
		t.Fatalf("max load=%d > expected bounded ceiling=%d", maxLoad, expectedMax)
	}
}

func TestExpansionMigrationRatioNearOneOverNewNodeCount(t *testing.T) {
	const oldNodeCount = 15
	const keyCount = 100000

	configs := make([]boundedhash.NodeConfig, 0, oldNodeCount)
	for i := 0; i < oldNodeCount; i++ {
		configs = append(configs, boundedhash.NodeConfig{
			ID:     boundedhash.NodeID(fmt.Sprintf("migration-old-%02d", i)),
			Zone:   boundedhash.Zone(fmt.Sprintf("migration-zone-%02d", i)),
			Rack:   boundedhash.Rack(fmt.Sprintf("migration-rack-%02d", i)),
			Weight: 1,
		})
	}
	router, err := boundedhash.NewRouterWithNodes(configs, boundedhash.WithVirtualNodesPerWeight(128))
	if err != nil {
		t.Fatal(err)
	}
	before := router.RingSnapshot()

	keys := make([]string, keyCount)
	for i := range keys {
		keys[i] = fmt.Sprintf("migration-key-%06d", i)
	}

	added := boundedhash.NodeConfig{
		ID:     "migration-new-15",
		Zone:   "migration-zone-new",
		Rack:   "migration-rack-new",
		Weight: 1,
	}
	if _, err := router.AddNode(added); err != nil {
		t.Fatal(err)
	}
	after := router.RingSnapshot()
	report := boundedhash.CompareRings(keys, before, after)

	expected := 1.0 / (oldNodeCount + 1)
	t.Logf("expansion moved=%d ratio=%.5f expected=%.5f", report.Moved, report.MigrationRatio, expected)
	if report.Moved != len(report.ChangedKeys) {
		t.Fatalf("Moved=%d but ChangedKeys len=%d", report.Moved, len(report.ChangedKeys))
	}
	if math.Abs(report.MigrationRatio-expected) > 0.015 {
		t.Fatalf("migration ratio %.5f not close to 1/%d=%.5f", report.MigrationRatio, oldNodeCount+1, expected)
	}
	for id, count := range report.NewCounts {
		if count == 0 {
			t.Errorf("new ring placement has empty node %s", id)
		}
	}
}

func TestRemovalMigrationRatioNearOneOverOldNodeCount(t *testing.T) {
	const nodeCount = 16
	const keyCount = 50000
	configs := make([]boundedhash.NodeConfig, 0, nodeCount)
	for i := 0; i < nodeCount; i++ {
		configs = append(configs, boundedhash.NodeConfig{
			ID:     boundedhash.NodeID(fmt.Sprintf("remove-node-%02d", i)),
			Zone:   boundedhash.Zone(fmt.Sprintf("remove-zone-%02d", i)),
			Rack:   boundedhash.Rack(fmt.Sprintf("remove-rack-%02d", i)),
			Weight: 1,
		})
	}
	router, err := boundedhash.NewRouterWithNodes(configs, boundedhash.WithVirtualNodesPerWeight(128))
	if err != nil {
		t.Fatal(err)
	}
	before := router.RingSnapshot()
	keys := make([]string, keyCount)
	for i := range keys {
		keys[i] = fmt.Sprintf("removal-key-%06d", i)
	}

	if err := router.RemoveNode("remove-node-07"); err != nil {
		t.Fatal(err)
	}
	report := router.MigrationReport(keys, before)
	expected := 1.0 / nodeCount
	t.Logf("removal moved=%d ratio=%.5f expected~%.5f", report.Moved, report.MigrationRatio, expected)
	if math.Abs(report.MigrationRatio-expected) > 0.02 {
		t.Fatalf("removal ratio %.5f not close to 1/%d=%.5f", report.MigrationRatio, nodeCount, expected)
	}
	assertZeroLoad(t, router)
}

func TestRouteReplicasCrossZoneAndRack(t *testing.T) {
	configs := []boundedhash.NodeConfig{
		{ID: "z1-r1", Zone: "zone-a", Rack: "rack-a1", Weight: 1},
		{ID: "z1-r2", Zone: "zone-a", Rack: "rack-a2", Weight: 1},
		{ID: "z2-r1", Zone: "zone-b", Rack: "rack-b1", Weight: 1},
		{ID: "z2-r2", Zone: "zone-b", Rack: "rack-b2", Weight: 1},
		{ID: "z3-r1", Zone: "zone-c", Rack: "rack-c1", Weight: 1},
		{ID: "z3-r2", Zone: "zone-c", Rack: "rack-c2", Weight: 1},
	}
	router, err := boundedhash.NewRouterWithNodes(configs, boundedhash.WithVirtualNodesPerWeight(128))
	if err != nil {
		t.Fatal(err)
	}

	for i := 0; i < 200; i++ {
		key := fmt.Sprintf("cross-rack-key-%04d", i)
		set, err := router.RouteReplicas(key, 3, boundedhash.WithFaultDomainIsolation())
		if err != nil {
			t.Fatalf("RouteReplicas(%s): %v", key, err)
		}
		assertUniqueIDs(t, set.NodeIDs())
		assertUniqueDomains(t, "zone", set.Zones())
		assertUniqueDomains(t, "rack", set.Racks())
		if len(set.Zones()) != 3 || len(set.Racks()) != 3 {
			t.Fatalf("expected 3 distinct zones and racks, got zones=%v racks=%v", set.Zones(), set.Racks())
		}
		set.Release()
		assertZeroLoad(t, router)
	}
}

func TestRouteReplicasConcurrentDomainSafety(t *testing.T) {
	configs := []boundedhash.NodeConfig{
		{ID: "p1", Zone: "z1", Rack: "r1"},
		{ID: "p2", Zone: "z1", Rack: "r2"},
		{ID: "p3", Zone: "z2", Rack: "r3"},
		{ID: "p4", Zone: "z2", Rack: "r4"},
		{ID: "p5", Zone: "z3", Rack: "r5"},
		{ID: "p6", Zone: "z3", Rack: "r6"},
		{ID: "p7", Zone: "z4", Rack: "r7"},
		{ID: "p8", Zone: "z4", Rack: "r8"},
	}
	router, err := boundedhash.NewRouterWithNodes(configs, boundedhash.WithVirtualNodesPerWeight(128))
	if err != nil {
		t.Fatal(err)
	}

	const workers = 32
	const iterations = 8
	var wg sync.WaitGroup
	var mu sync.Mutex
	sets := make([]*boundedhash.ReplicaSet, 0, workers*iterations)
	errCh := make(chan error, workers)

	for worker := 0; worker < workers; worker++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				set, err := router.RouteReplicas("concurrent-replica-hot", 4, boundedhash.WithFaultDomainIsolation())
				if err != nil {
					errCh <- err
					return
				}
				mu.Lock()
				sets = append(sets, set)
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatalf("concurrent RouteReplicas failed: %v", err)
		}
	}

	if want := int64(len(sets) * 4); router.TotalLoad() != want {
		t.Fatalf("total replica load=%d, want %d", router.TotalLoad(), want)
	}
	for _, set := range sets {
		assertUniqueIDs(t, set.NodeIDs())
		assertUniqueDomains(t, "zone", set.Zones())
		assertUniqueDomains(t, "rack", set.Racks())
	}
	for _, set := range sets {
		set.Release()
	}
	assertZeroLoad(t, router)
}

func TestReplicaDomainShortageErrorAndDegrade(t *testing.T) {
	configs := []boundedhash.NodeConfig{
		{ID: "same-zone-a", Zone: "only-zone", Rack: "rack-a"},
		{ID: "same-zone-b", Zone: "only-zone", Rack: "rack-b"},
		{ID: "other-zone-c", Zone: "other-zone", Rack: "rack-c"},
	}
	router, err := boundedhash.NewRouterWithNodes(configs, boundedhash.WithVirtualNodesPerWeight(64))
	if err != nil {
		t.Fatal(err)
	}

	_, err = router.RouteReplicas("domain-short", 3, boundedhash.WithZoneIsolation())
	if !errors.Is(err, boundedhash.ErrInsufficientFaultDomains) {
		t.Fatalf("strict error = %v, want ErrInsufficientFaultDomains", err)
	}
	assertZeroLoad(t, router)

	set, err := router.RouteReplicas("domain-short", 3,
		boundedhash.WithZoneIsolation(),
		boundedhash.WithDegradeOnDomainShortage(),
	)
	if err != nil {
		t.Fatalf("degraded RouteReplicas failed: %v", err)
	}
	defer set.Release()
	if !set.Degraded {
		t.Fatalf("expected degraded replica set, result=%+v", set)
	}
	assertUniqueIDs(t, set.NodeIDs())
	if len(uniqueZones(set.Zones())) != 2 {
		t.Fatalf("degraded set should use 2 zones, got %v", set.Zones())
	}
}

func TestDrainStopsNewReservationsButReleasesExisting(t *testing.T) {
	router, err := boundedhash.NewRouterWithNodes(hotspotNodes(8), boundedhash.WithVirtualNodesPerWeight(128))
	if err != nil {
		t.Fatal(err)
	}
	key := "drain-hot-key"
	first, err := router.Route(key)
	if err != nil {
		t.Fatal(err)
	}
	drained := router.RingSnapshot().Primary(key).ID()
	if first.NodeID() != drained {
		t.Fatalf("first route node=%s, ring primary=%s", first.NodeID(), drained)
	}
	if err := router.DrainNode(drained); err != nil {
		t.Fatal(err)
	}
	if load, ok := router.NodeLoad(drained); !ok || load != 1 {
		t.Fatalf("drained node initial load=%d ok=%v, want 1", load, ok)
	}

	leases := []*boundedhash.Lease{first}
	for i := 0; i < 32; i++ {
		lease, err := router.Route(key)
		if err != nil {
			releaseLeases(leases)
			t.Fatalf("overflow route %d failed after drain: %v", i, err)
		}
		if lease.NodeID() == drained {
			lease.Release()
			releaseLeases(leases)
			t.Fatalf("drained node %s accepted new reservation", drained)
		}
		leases = append(leases, lease)
	}

	drainedNode, ok := router.GetNode(drained)
	if !ok {
		t.Fatal("drained node disappeared")
	}
	if got := drainedNode.Load(); got != 1 {
		t.Fatalf("drained node load during drain=%d, want only original lease=1", got)
	}
	releaseLeases(leases)
	assertZeroLoad(t, router)
}

func TestConcurrentRoutesAddRemoveAndCountersNeverLeak(t *testing.T) {
	base := hotspotNodes(4)
	router, err := boundedhash.NewRouterWithNodes(base, boundedhash.WithVirtualNodesPerWeight(64))
	if err != nil {
		t.Fatal(err)
	}

	const routeWorkers = 16
	const routeIterations = 100
	var routeWG sync.WaitGroup
	errCh := make(chan error, routeWorkers*routeIterations)
	for worker := 0; worker < routeWorkers; worker++ {
		routeWG.Add(1)
		go func(worker int) {
			defer routeWG.Done()
			for i := 0; i < routeIterations; i++ {
				key := fmt.Sprintf("mixed-key-%d", (worker+i)%5)
				lease, err := router.Route(key)
				if err != nil {
					errCh <- err
					return
				}
				lease.Release()
			}
		}(worker)
	}

	const topologyCycles = 120
	var topologyWG sync.WaitGroup
	topologyWG.Add(1)
	go func() {
		defer topologyWG.Done()
		for cycle := 0; cycle < topologyCycles; cycle++ {
			id := boundedhash.NodeID(fmt.Sprintf("dynamic-%04d", cycle))
			config := boundedhash.NodeConfig{
				ID:     id,
				Zone:   boundedhash.Zone(fmt.Sprintf("dynamic-zone-%d", cycle%4)),
				Rack:   boundedhash.Rack(fmt.Sprintf("dynamic-rack-%04d", cycle)),
				Weight: 1,
			}
			if _, err := router.AddNode(config); err != nil {
				errCh <- err
				return
			}
			if lease, err := router.Route("topology-key"); err == nil {
				lease.Release()
			}
			if err := router.RemoveNode(id); err != nil {
				errCh <- err
				return
			}
		}
	}()

	topologyWG.Wait()
	routeWG.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatalf("concurrent topology/route error: %v", err)
		}
	}
	assertZeroLoad(t, router)
}

func TestConcurrentRouteCountersZeroAfterRelease(t *testing.T) {
	router, err := boundedhash.NewRouterWithNodes(hotspotNodes(8), boundedhash.WithVirtualNodesPerWeight(128))
	if err != nil {
		t.Fatal(err)
	}

	const workers = 64
	const iterations = 100
	var wg sync.WaitGroup
	errCh := make(chan error, workers)
	for worker := 0; worker < workers; worker++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				key := fmt.Sprintf("leak-key-%03d", (worker+i)%32)
				lease, err := router.Route(key)
				if err != nil {
					errCh <- err
					return
				}
				lease.Release()
			}
		}(worker)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}
	assertZeroLoad(t, router)
}

func assertUniqueIDs(t *testing.T, ids []boundedhash.NodeID) {
	t.Helper()
	seen := make(map[boundedhash.NodeID]struct{}, len(ids))
	for _, id := range ids {
		if _, ok := seen[id]; ok {
			t.Fatalf("duplicate physical node %s in replicas %v", id, ids)
		}
		seen[id] = struct{}{}
	}
}

func assertUniqueDomains[T ~string](t *testing.T, label string, domains []T) {
	t.Helper()
	seen := make(map[string]struct{}, len(domains))
	for _, domain := range domains {
		key := string(domain)
		if _, ok := seen[key]; ok {
			t.Fatalf("duplicate %s domain %q in %v", label, key, domains)
		}
		seen[key] = struct{}{}
	}
}

func uniqueZones(zones []boundedhash.Zone) map[boundedhash.Zone]struct{} {
	result := make(map[boundedhash.Zone]struct{}, len(zones))
	for _, zone := range zones {
		result[zone] = struct{}{}
	}
	return result
}

func loadMap(router *boundedhash.Router) map[boundedhash.NodeID]int64 {
	result := make(map[boundedhash.NodeID]int64)
	for _, node := range router.ListNodes() {
		result[node.ID()] = node.Load()
	}
	return result
}

const DefaultTestFactor = 1.25
