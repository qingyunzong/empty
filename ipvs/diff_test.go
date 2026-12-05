package ipvs

import (
	"fmt"
	"testing"
	"time"
)

var testEpoch = time.Unix(1_700_000_000, 0)

func countOps(ops []Op) map[OpKind]int {
	counts := map[OpKind]int{}
	for _, op := range ops {
		counts[op.Kind]++
	}
	return counts
}

func assertOrdered(t *testing.T, ops []Op) {
	t.Helper()
	for i := 1; i < len(ops); i++ {
		if ops[i].Kind < ops[i-1].Kind {
			t.Fatalf("ops not ordered by kind at %d: %v after %v", i, ops[i], ops[i-1])
		}
	}
}

func TestDiffGracefulTerminationLifecycle(t *testing.T) {
	grace := 30 * time.Second
	vsKey := VSKey{Address: "10.96.0.1", Port: 80, Protocol: ProtocolTCP}
	rsKey := RSKey{VS: vsKey, Address: "10.1.0.1", Port: 8080}

	current := NewTable()
	current.VirtualServers[vsKey] = &VirtualServer{Key: vsKey, Scheduler: SchedulerRR}
	current.RealServers[rsKey] = &RealServer{Key: rsKey, Weight: 1, ActiveConns: 3}

	// Step 1: endpoint becomes Terminating -> weight 0, never DelRS.
	desired := NewTable()
	desired.VirtualServers[vsKey] = &VirtualServer{Key: vsKey, Scheduler: SchedulerRR}
	desired.RealServers[rsKey] = &RealServer{Key: rsKey, Weight: 0, Terminating: true}

	ops := Diff(desired, current, testEpoch, grace)
	if len(ops) != 1 || ops[0].Kind != OpUpdateRS {
		t.Fatalf("terminating endpoint must yield a single UpdateRS, got %v", ops)
	}
	if ops[0].RS.Weight != 0 || !ops[0].RS.Terminating {
		t.Errorf("UpdateRS must set weight 0 + Terminating, got %+v", ops[0].RS)
	}
	if !ops[0].RS.TerminatingSince.Equal(testEpoch) {
		t.Errorf("TerminatingSince = %v, want %v", ops[0].RS.TerminatingSince, testEpoch)
	}
	Apply(current, ops)

	// Step 2: endpoint vanishes from the slices while connections are
	// active and grace has not elapsed -> keep draining, no ops.
	desired2 := NewTable()
	desired2.VirtualServers[vsKey] = &VirtualServer{Key: vsKey, Scheduler: SchedulerRR}
	if ops := Diff(desired2, current, testEpoch.Add(5*time.Second), grace); len(ops) != 0 {
		t.Fatalf("draining backend with active conns must not be touched, got %v", ops)
	}

	// Step 3: connections drain to zero -> DelRS.
	current.RealServers[rsKey].ActiveConns = 0
	ops = Diff(desired2, current, testEpoch.Add(6*time.Second), grace)
	if len(ops) != 1 || ops[0].Kind != OpDelRS {
		t.Fatalf("drained backend must be deleted, got %v", ops)
	}

	// Step 4: grace period expiry forces deletion even with live conns.
	current.RealServers[rsKey].ActiveConns = 2
	ops = Diff(desired2, current, testEpoch.Add(grace+time.Second), grace)
	if len(ops) != 1 || ops[0].Kind != OpDelRS {
		t.Fatalf("expired grace period must force DelRS, got %v", ops)
	}
	if ops[0].Reason != "grace-period-expired" {
		t.Errorf("reason = %q, want grace-period-expired", ops[0].Reason)
	}
}

func TestDiffVSAndMasqChanges(t *testing.T) {
	vsKey := VSKey{Address: "10.96.0.1", Port: 80, Protocol: ProtocolTCP}
	current := NewTable()
	current.VirtualServers[vsKey] = &VirtualServer{Key: vsKey, Scheduler: SchedulerRR}
	current.MasqueradeCIDRs["10.0.0.0/8"] = true

	desired := NewTable()
	desired.VirtualServers[vsKey] = &VirtualServer{Key: vsKey, Scheduler: SchedulerLC}
	desired.MasqueradeCIDRs["10.1.0.0/16"] = true

	ops := Diff(desired, current, testEpoch, time.Minute)
	counts := countOps(ops)
	if counts[OpUpdateVS] != 1 || counts[OpAddMasq] != 1 || counts[OpDelMasq] != 1 {
		t.Fatalf("want UpdateVS+AddMasq+DelMasq, got %v", ops)
	}
	Apply(current, ops)
	if ops := Diff(desired, current, testEpoch, time.Minute); len(ops) != 0 {
		t.Fatalf("diff must converge to empty after apply, got %v", ops)
	}
}

// buildFleet generates nSvc services, each with TCP+UDP ports and nEps
// endpoints whose IPs embed the generation marker.
func buildFleet(nSvc, nEps, gen int, terminatingSvc map[int]bool) ([]*Service, []*EndpointSlice) {
	var services []*Service
	var slices []*EndpointSlice
	for i := 0; i < nSvc; i++ {
		name := fmt.Sprintf("svc-%d", i)
		services = append(services, &Service{
			Namespace:  "default",
			Name:       name,
			Type:       "ClusterIP",
			ClusterIPs: []string{fmt.Sprintf("10.96.%d.%d", i/256, i%256)},
			Ports: []ServicePort{
				{Name: "tcp", Protocol: ProtocolTCP, Port: 80, TargetPort: 8080},
				{Name: "udp", Protocol: ProtocolUDP, Port: 53, TargetPort: 5353},
			},
		})
		var eps []Endpoint
		for j := 0; j < nEps; j++ {
			ep := Endpoint{
				Addresses: []string{fmt.Sprintf("10.%d.%d.%d", i%200, gen, j+1)},
				NodeName:  "node-a",
				Ready:     true,
			}
			if terminatingSvc[i] {
				ep.Ready = false
				ep.Terminating = true
			}
			eps = append(eps, ep)
		}
		slices = append(slices, &EndpointSlice{
			ServiceName: "default/" + name,
			AddressType: "IPv4",
			Endpoints:   eps,
		})
	}
	return services, slices
}

func TestRollingUpdateMinimalDiffIdempotent(t *testing.T) {
	planner := &Planner{NodeName: "node-a"}
	const nSvc, nEps, nPorts = 200, 4, 2

	// Initial sync from an empty table.
	svcs, slices := buildFleet(nSvc, nEps, 0, nil)
	desired := planner.BuildDesired(svcs, slices)
	current := NewTable()

	ops := Diff(desired, current, testEpoch, time.Minute)
	counts := countOps(ops)
	if counts[OpAddVS] != nSvc*nPorts || counts[OpAddRS] != nSvc*nPorts*nEps {
		t.Fatalf("initial sync: got %v", counts)
	}
	assertOrdered(t, ops)
	Apply(current, ops)

	// Idempotent: a second diff against identical input is empty.
	if ops := Diff(desired, current, testEpoch, time.Minute); len(ops) != 0 {
		t.Fatalf("diff must be idempotent, got %d ops: %v...", len(ops), ops[:1])
	}

	// Rolling update on 10% of the fleet: endpoint IPs change.
	svcs2, slices2 := buildFleet(nSvc, nEps, 0, nil)
	_, slicesGen1 := buildFleet(nSvc, nEps, 1, nil)
	for i := 0; i < nSvc/10; i++ {
		slices2[i] = slicesGen1[i]
	}
	desired2 := planner.BuildDesired(svcs2, slices2)

	ops = Diff(desired2, current, testEpoch, time.Minute)
	counts = countOps(ops)
	changed := nSvc / 10 * nPorts * nEps
	if counts[OpAddRS] != changed || counts[OpDelRS] != changed {
		t.Fatalf("rolling update must touch only changed RS, got %v", counts)
	}
	if counts[OpAddVS] != 0 || counts[OpUpdateVS] != 0 || counts[OpDelVS] != 0 {
		t.Fatalf("rolling update must not touch VSes, got %v", counts)
	}
	assertOrdered(t, ops)
	Apply(current, ops)
	if ops := Diff(desired2, current, testEpoch, time.Minute); len(ops) != 0 {
		t.Fatalf("post-rollout diff must converge, got %d ops", len(ops))
	}

	// Terminating rollout on svc-0: old endpoints go Terminating (kept
	// at weight 0) while the new generation is added.
	svcs3, slices3 := buildFleet(nSvc, nEps, 0, nil)
	for i := 1; i < nSvc/10; i++ {
		slices3[i] = slicesGen1[i]
	}
	_, slicesTerm := buildFleet(nSvc, nEps, 1, map[int]bool{0: true})
	slices3[0] = slicesTerm[0] // svc-0: gen-1 endpoints now terminating
	desired3 := planner.BuildDesired(svcs3, slices3)

	ops = Diff(desired3, current, testEpoch, time.Minute)
	counts = countOps(ops)
	// svc-0: nPorts*nEps terminating RS driven to weight 0, none deleted.
	if counts[OpUpdateRS] != nPorts*nEps {
		t.Fatalf("terminating rollout must emit %d UpdateRS, got %v", nPorts*nEps, counts)
	}
	if counts[OpDelRS] != 0 || counts[OpAddRS] != 0 {
		t.Fatalf("terminating rollout must not add/delete RS, got %v", counts)
	}
	for _, op := range ops {
		if op.RS != nil && (op.RS.Weight != 0 || !op.RS.Terminating) {
			t.Fatalf("terminating UpdateRS must carry weight 0: %v", op)
		}
	}
	Apply(current, ops)
	if ops := Diff(desired3, current, testEpoch, time.Minute); len(ops) != 0 {
		t.Fatalf("terminating rollout diff must converge, got %d ops", len(ops))
	}
}
