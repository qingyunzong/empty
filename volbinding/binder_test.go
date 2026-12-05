package volbinding

import (
	"errors"
	"fmt"
	"sync"
	"testing"
)

const GiB int64 = 1 << 30

func zoneRequirement(zone string) LabelSelectorRequirement {
	return LabelSelectorRequirement{
		Key:      LabelZone,
		Operator: SelectorOpIn,
		Values:   []string{zone},
	}
}

func zoneAffinity(zone string) *NodeAffinity {
	return &NodeAffinity{Required: []LabelSelectorRequirement{zoneRequirement(zone)}}
}

func newTestBinder() *Binder {
	b := NewBinder()
	b.AddNode(&Node{Name: "node-z1-a", Labels: map[string]string{
		LabelZone: "z1", LabelHostname: "node-z1-a",
	}})
	b.AddNode(&Node{Name: "node-z1-b", Labels: map[string]string{
		LabelZone: "z1", LabelHostname: "node-z1-b",
	}})
	b.AddNode(&Node{Name: "node-z2-a", Labels: map[string]string{
		LabelZone: "z2", LabelHostname: "node-z2-a",
	}})

	b.AddStorageClass(&StorageClass{Name: "local-wffc", BindingMode: BindingWaitForFirstConsumer})
	b.AddStorageClass(&StorageClass{
		Name:        "zonal-wffc",
		BindingMode: BindingWaitForFirstConsumer,
		AllowedTopologies: []LabelSelectorRequirement{
			{Key: LabelZone, Operator: SelectorOpIn, Values: []string{"z1", "z2"}},
		},
	})
	b.AddStorageClass(&StorageClass{Name: "imm", BindingMode: BindingImmediate})

	b.AddStoragePool(&StoragePool{
		Name: "pool-z1", StorageClass: "zonal-wffc", Capacity: 10 * GiB,
		Topology: []LabelSelectorRequirement{zoneRequirement("z1")},
	})
	b.AddStoragePool(&StoragePool{
		Name: "pool-z2", StorageClass: "zonal-wffc", Capacity: 10 * GiB,
		Topology: []LabelSelectorRequirement{zoneRequirement("z2")},
	})
	return b
}

func claim(namespace, name, class string, size int64, modes ...AccessMode) *PersistentVolumeClaim {
	return &PersistentVolumeClaim{
		Name:         name,
		Namespace:    namespace,
		StorageClass: class,
		Size:         size,
		AccessModes:  modes,
	}
}

func podWithClaims(namespace, name string, vols ...PodVolume) *Pod {
	return &Pod{Name: name, Namespace: namespace, Volumes: vols}
}

func volume(claimName string, readOnly bool) PodVolume {
	return PodVolume{Name: "v-" + claimName, ClaimName: claimName, ReadOnly: readOnly}
}

func mapClaims(plan *BindingPlan) map[string]ClaimPlan {
	out := make(map[string]ClaimPlan, len(plan.Claims))
	for _, cp := range plan.Claims {
		out[cp.Claim.String()] = cp
	}
	return out
}

// TestAggregateCapacityExceeded verifies that two claims which individually fit
// a pool are rejected once their combined size exceeds the pool quota.
func TestAggregateCapacityExceeded(t *testing.T) {
	b := newTestBinder()
	b.AddStoragePool(&StoragePool{
		Name: "tiny-z1", StorageClass: "local-wffc", Capacity: 6 * GiB,
		Topology: []LabelSelectorRequirement{zoneRequirement("z1")},
	})

	b.AddPVC(claim("ns", "c1", "local-wffc", 4*GiB, ModeRWO))
	b.AddPVC(claim("ns", "c2", "local-wffc", 4*GiB, ModeRWO))
	pod := podWithClaims("ns", "p1", volume("c1", false), volume("c2", false))

	if _, err := b.Filter(pod, "node-z1-a"); !errors.Is(err, ErrUnschedulable) {
		t.Fatalf("expected aggregate capacity rejection, got %v", err)
	}

	solo := podWithClaims("ns", "solo", volume("c1", false))
	plan, err := b.Filter(solo, "node-z1-a")
	if err != nil {
		t.Fatalf("single claim should fit: %v", err)
	}
	if plan.Claims[0].Dynamic == nil {
		t.Fatalf("expected dynamic binding, got %+v", plan.Claims[0])
	}
}

// TestConcurrentStaticPVNoDoubleBooking launches many Pods racing for one PV
// and asserts exactly one winner with no double sell.
func TestConcurrentStaticPVNoDoubleBooking(t *testing.T) {
	b := newTestBinder()
	b.AddPV(&PersistentVolume{
		Name: "pv-only", Capacity: 5 * GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "local-wffc", NodeAffinity: zoneAffinity("z1"),
	})

	const n = 32
	var plans []*BindingPlan
	var podKeys []PodKey
	for i := 0; i < n; i++ {
		name := fmt.Sprintf("c-%d", i)
		b.AddPVC(claim("ns", name, "local-wffc", GiB, ModeRWO))
		pod := podWithClaims("ns", fmt.Sprintf("p-%d", i), volume(name, false))
		plan, err := b.Filter(pod, "node-z1-a")
		if err != nil {
			t.Fatalf("filter pod %d: %v", i, err)
		}
		plans = append(plans, plan)
		podKeys = append(podKeys, pod.Key())
	}

	var wg sync.WaitGroup
	var winners int
	var mu sync.Mutex
	start := make(chan struct{})
	for i := range plans {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			<-start
			if err := b.Reserve(podKeys[i], plans[i]); err == nil {
				mu.Lock()
				winners++
				mu.Unlock()
			}
		}(i)
	}
	close(start)
	wg.Wait()

	if winners != 1 {
		t.Fatalf("expected exactly one winner, got %d", winners)
	}
	owner, ok := b.PVOwner("pv-only")
	if !ok {
		t.Fatal("pv-only should be reserved")
	}
	for i, key := range podKeys {
		if key == owner {
			continue
		}
		if err := b.Reserve(key, plans[i]); !errors.Is(err, ErrConflict) {
			t.Fatalf("loser %d reserve: expected conflict, got %v", i, err)
		}
	}
}

// TestUnreserveRollback checks that Unreserve releases both static PV locks
// and dynamic pool quota, and is idempotent.
func TestUnreserveRollback(t *testing.T) {
	b := newTestBinder()
	b.AddPV(&PersistentVolume{
		Name: "pv-1", Capacity: 2 * GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "local-wffc", NodeAffinity: zoneAffinity("z1"),
	})
	b.AddPVC(claim("ns", "static-c", "local-wffc", GiB, ModeRWO))
	b.AddPVC(claim("ns", "dyn-c", "zonal-wffc", 3*GiB, ModeRWO))
	pod := podWithClaims("ns", "p", volume("static-c", false), volume("dyn-c", false))

	plan, err := b.Filter(pod, "node-z1-a")
	if err != nil {
		t.Fatalf("filter: %v", err)
	}
	if err := b.Reserve(pod.Key(), plan); err != nil {
		t.Fatalf("reserve: %v", err)
	}
	if !b.IsPVReserved("pv-1") || b.PoolUsed("pool-z1") != 3*GiB {
		t.Fatalf("unexpected state after reserve: pv reserved=%v pool used=%d",
			b.IsPVReserved("pv-1"), b.PoolUsed("pool-z1"))
	}

	b.Unreserve(pod.Key())
	b.Unreserve(pod.Key()) // idempotent

	if b.IsPVReserved("pv-1") {
		t.Fatal("PV should be released after Unreserve")
	}
	if b.PoolUsed("pool-z1") != 0 {
		t.Fatalf("pool quota should be released, used=%d", b.PoolUsed("pool-z1"))
	}
	if b.IsReserved(pod.Key()) {
		t.Fatal("pod reservation should be gone")
	}

	if err := b.Reserve(pod.Key(), plan); err != nil {
		t.Fatalf("re-reserve after rollback: %v", err)
	}
}

// TestCrossZoneDelayedBindingNoDeadlock is the core anti-deadlock scenario:
// two unbound zonal claims must land in one common zone instead of being
// pre-bound across different zones.
func TestCrossZoneDelayedBindingNoDeadlock(t *testing.T) {
	b := newTestBinder()
	b.AddPV(&PersistentVolume{
		Name: "pv-a-z1", Capacity: GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "zonal-wffc", NodeAffinity: zoneAffinity("z1"),
	})
	b.AddPV(&PersistentVolume{
		Name: "pv-a-z2", Capacity: GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "zonal-wffc", NodeAffinity: zoneAffinity("z2"),
	})

	b.AddPVC(claim("ns", "a", "zonal-wffc", GiB, ModeRWO))
	b.AddPVC(claim("ns", "b", "zonal-wffc", GiB, ModeRWO))
	pod := podWithClaims("ns", "p", volume("a", false), volume("b", false))

	plan, err := b.Filter(pod, "node-z1-a")
	if err != nil {
		t.Fatalf("zone1 filter: %v", err)
	}
	byClaim := mapClaims(plan)
	if byClaim["ns/a"].Static == nil || byClaim["ns/a"].Static.PVName != "pv-a-z1" {
		t.Fatalf("claim a should use pv-a-z1, got %+v", byClaim["ns/a"])
	}
	if byClaim["ns/b"].Dynamic == nil || byClaim["ns/b"].Dynamic.PoolName != "pool-z1" {
		t.Fatalf("claim b should be dynamically provisioned in pool-z1, got %+v", byClaim["ns/b"])
	}

	plan2, err := b.Filter(pod, "node-z2-a")
	if err != nil {
		t.Fatalf("zone2 filter: %v", err)
	}
	byClaim2 := mapClaims(plan2)
	if byClaim2["ns/a"].Static == nil || byClaim2["ns/a"].Static.PVName != "pv-a-z2" {
		t.Fatalf("claim a should use pv-a-z2, got %+v", byClaim2["ns/a"])
	}
	if byClaim2["ns/b"].Dynamic == nil || byClaim2["ns/b"].Dynamic.PoolName != "pool-z2" {
		t.Fatalf("claim b should be dynamically provisioned in pool-z2, got %+v", byClaim2["ns/b"])
	}

	if err := b.Reserve(pod.Key(), plan); err != nil {
		t.Fatalf("reserve zone1 plan: %v", err)
	}
	if b.PoolUsed("pool-z1") != GiB {
		t.Fatalf("pool-z1 should hold one GiB, got %d", b.PoolUsed("pool-z1"))
	}
}

// TestBoundPVNodeAffinityRejectsOtherZone ensures already bound PVs pin the
// Pod to their topology.
func TestBoundPVNodeAffinityRejectsOtherZone(t *testing.T) {
	b := newTestBinder()
	b.AddPV(&PersistentVolume{
		Name: "bound-z2", Capacity: GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "local-wffc", NodeAffinity: zoneAffinity("z2"),
		ClaimName: "tied", ClaimNamespace: "ns",
	})
	pvc := claim("ns", "tied", "local-wffc", GiB, ModeRWO)
	pvc.BoundPVName = "bound-z2"
	b.AddPVC(pvc)
	pod := podWithClaims("ns", "p", volume("tied", false))

	if _, err := b.Filter(pod, "node-z1-a"); !errors.Is(err, ErrUnschedulable) {
		t.Fatalf("zone1 must reject z2-bound PV, got %v", err)
	}
	if _, err := b.Filter(pod, "node-z2-a"); err != nil {
		t.Fatalf("zone2 must accept its bound PV, got %v", err)
	}
}

// TestROXSharing verifies read-only shared volumes can be held by many Pods
// while a read-write claim stays exclusive.
func TestROXSharing(t *testing.T) {
	b := newTestBinder()
	b.AddPV(&PersistentVolume{
		Name:         "shared-rox",
		Capacity:     2 * GiB,
		AccessModes:  []AccessMode{ModeRWO, ModeROX},
		StorageClass: "local-wffc",
		NodeAffinity: zoneAffinity("z1"),
	})

	for i := 0; i < 2; i++ {
		cName := fmt.Sprintf("ro-%d", i)
		b.AddPVC(claim("ns", cName, "local-wffc", GiB, ModeROX))
		pod := podWithClaims("ns", fmt.Sprintf("ro-pod-%d", i), volume(cName, true))
		plan, err := b.Filter(pod, "node-z1-a")
		if err != nil {
			t.Fatalf("filter ro pod %d: %v", i, err)
		}
		if err := b.Reserve(pod.Key(), plan); err != nil {
			t.Fatalf("reserve ro pod %d: %v", i, err)
		}
	}
	if len(b.pvOwners["shared-rox"]) != 2 {
		t.Fatalf("ROX PV should have 2 sharing owners, got %d", len(b.pvOwners["shared-rox"]))
	}

	// A read-write claim must not be able to take the shared PV; class
	// zonal-wffc provides a dynamic fallback on the same node.
	b.AddPVC(claim("ns", "rw", "zonal-wffc", GiB, ModeRWO))
	rwPod := podWithClaims("ns", "rw-pod", volume("rw", false))
	rwPlan, err := b.Filter(rwPod, "node-z1-a")
	if err != nil {
		t.Fatalf("rw pod should fall back to dynamic provisioning: %v", err)
	}
	if err := b.Reserve(rwPod.Key(), rwPlan); err != nil {
		t.Fatalf("rw reserve: %v", err)
	}
	if cp := mapClaims(rwPlan)["ns/rw"]; cp.Static != nil {
		t.Fatalf("rw claim must not bind the shared ROX PV, got %+v", cp)
	}
}

// TestMixedImmediateAndWFFC exercises a Pod mounting one Immediate and one
// WaitForFirstConsumer claim together.
func TestMixedImmediateAndWFFC(t *testing.T) {
	b := newTestBinder()
	// Immediate class allowed only in zone 1.
	b.AddStorageClass(&StorageClass{
		Name:              "imm-z1",
		BindingMode:       BindingImmediate,
		AllowedTopologies: []LabelSelectorRequirement{zoneRequirement("z1")},
	})
	b.AddPVC(claim("ns", "imm-c", "imm-z1", GiB, ModeRWO))
	b.AddPVC(claim("ns", "wffc-c", "zonal-wffc", 2*GiB, ModeRWO))
	pod := podWithClaims("ns", "mixed", volume("imm-c", false), volume("wffc-c", false))

	if _, err := b.Filter(pod, "node-z2-a"); !errors.Is(err, ErrUnschedulable) {
		t.Fatalf("zone2 must reject immediate class topology, got %v", err)
	}
	plan, err := b.Filter(pod, "node-z1-a")
	if err != nil {
		t.Fatalf("zone1 mixed filter: %v", err)
	}
	byClaim := mapClaims(plan)
	if byClaim["ns/imm-c"].Dynamic != nil || byClaim["ns/imm-c"].Static != nil {
		t.Fatalf("immediate claim should carry no binding plan, got %+v", byClaim["ns/imm-c"])
	}
	if byClaim["ns/wffc-c"].Dynamic == nil {
		t.Fatalf("wffc claim should be dynamically provisioned, got %+v", byClaim["ns/wffc-c"])
	}
}

// TestBestFitLeastWaste ensures the smallest fitting PV wins to reduce waste
// and that one PV can never serve two claims of the same Pod.
func TestBestFitLeastWaste(t *testing.T) {
	b := newTestBinder()
	b.AddStoragePool(&StoragePool{
		Name: "local-pool-z1", StorageClass: "local-wffc", Capacity: 20 * GiB,
		Topology: []LabelSelectorRequirement{zoneRequirement("z1")},
	})
	b.AddPV(&PersistentVolume{
		Name: "big", Capacity: 10 * GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "local-wffc", NodeAffinity: zoneAffinity("z1"),
	})
	b.AddPV(&PersistentVolume{
		Name: "small", Capacity: 2 * GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "local-wffc", NodeAffinity: zoneAffinity("z1"),
	})
	b.AddPVC(claim("ns", "c", "local-wffc", GiB, ModeRWO))
	pod := podWithClaims("ns", "p", volume("c", false))

	plan, err := b.Filter(pod, "node-z1-a")
	if err != nil {
		t.Fatalf("filter: %v", err)
	}
	if got := mapClaims(plan)["ns/c"].Static.PVName; got != "small" {
		t.Fatalf("expected smallest fitting PV 'small', got %q", got)
	}

	// Two claims but only one compatible PV (the 10 GiB "big" PV is reused by
	// neither because the solver first assigns the smallest fit, then forbids
	// reusing any PV for the second claim). Add a second 2 GiB claim that only
	// "big" could fit so both static PVs are consumed, then a third claim must
	// go dynamic.
	b.AddPVC(claim("ns", "c2", "local-wffc", GiB, ModeRWO))
	b.AddPVC(claim("ns", "c3", "local-wffc", 12*GiB, ModeRWO))
	two := podWithClaims("ns", "p2", volume("c", false), volume("c2", false), volume("c3", false))
	plan2, err := b.Filter(two, "node-z1-a")
	if err != nil {
		t.Fatalf("two-claim filter: %v", err)
	}
	byClaim := mapClaims(plan2)
	usedStatic := map[string]bool{}
	for _, cp := range byClaim {
		if cp.Static != nil {
			if usedStatic[cp.Static.PVName] {
				t.Fatalf("PV %s assigned to two claims", cp.Static.PVName)
			}
			usedStatic[cp.Static.PVName] = true
		}
	}
	if len(usedStatic) != 2 {
		t.Fatalf("expected two distinct static bindings, got %d", len(usedStatic))
	}
	if byClaim["ns/c3"].Dynamic == nil {
		t.Fatalf("third claim must fall back to dynamic provisioning, got %+v", byClaim["ns/c3"])
	}
}

// TestScorePrefersLocalAffinityAndBalance sanity-checks Score stays in range
// and rewards node-local static PVs over purely dynamic plans.
func TestScorePrefersLocalAffinityAndBalance(t *testing.T) {
	b := newTestBinder()
	b.AddPV(&PersistentVolume{
		Name: "local", Capacity: GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "local-wffc", NodeAffinity: zoneAffinity("z1"),
	})
	b.AddPVC(claim("ns", "c-local", "local-wffc", GiB, ModeRWO))
	b.AddPVC(claim("ns", "c-dyn", "zonal-wffc", GiB, ModeRWO))

	localPod := podWithClaims("ns", "lp", volume("c-local", false))
	dynPod := podWithClaims("ns", "dp", volume("c-dyn", false))
	localPlan, err := b.Filter(localPod, "node-z1-a")
	if err != nil {
		t.Fatalf("local filter: %v", err)
	}
	dynPlan, err := b.Filter(dynPod, "node-z1-a")
	if err != nil {
		t.Fatalf("dyn filter: %v", err)
	}

	localScore := b.Score(localPlan)
	dynScore := b.Score(dynPlan)
	if localScore < 0 || localScore > 100 || dynScore < 0 || dynScore > 100 {
		t.Fatalf("scores out of range: local=%d dyn=%d", localScore, dynScore)
	}
	if localScore <= dynScore {
		t.Fatalf("expected local-affinity plan %d to outscore dynamic plan %d", localScore, dynScore)
	}
}

// TestFilterNodesAndEmptyPod covers the multi-node entry point and a Pod with
// no volumes, which is feasible on every registered node.
func TestFilterNodesAndEmptyPod(t *testing.T) {
	b := newTestBinder()
	empty := podWithClaims("ns", "empty")
	feasible := b.FilterNodes(empty)
	if len(feasible) != len(b.nodes) {
		t.Fatalf("empty pod feasible on %d nodes, want %d", len(feasible), len(b.nodes))
	}

	b.AddPV(&PersistentVolume{
		Name: "z2-only", Capacity: GiB, AccessModes: []AccessMode{ModeRWO},
		StorageClass: "static-only", NodeAffinity: zoneAffinity("z2"),
	})
	b.AddStorageClass(&StorageClass{Name: "static-only", BindingMode: BindingWaitForFirstConsumer})
	b.AddPVC(claim("ns", "z2c", "static-only", GiB, ModeRWO))
	pod := podWithClaims("ns", "z2pod", volume("z2c", false))
	feasible = b.FilterNodes(pod)
	if len(feasible) != 1 {
		t.Fatalf("zonal claim feasible on %d nodes, want 1", len(feasible))
	}
	if _, ok := feasible["node-z2-a"]; !ok {
		t.Fatalf("only node-z2-a should be feasible, got %v", feasible)
	}
}
