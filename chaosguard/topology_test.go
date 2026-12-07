package chaosguard_test

import (
	"math"
	"reflect"
	"testing"

	"prescreen.local/ps-7b5173ea85/chaosguard"
)

func newTestTopology(t *testing.T) *chaosguard.Topology {
	t.Helper()
	nodes := []chaosguard.Node{
		{ID: "gw", AZ: "az-a", Instances: 4, IngressShare: 0.6},
		{ID: "api", AZ: "az-a", Instances: 6, IngressShare: 0.4},
		{ID: "order", AZ: "az-b", Instances: 8, IngressShare: 0},
		{ID: "inventory", AZ: "az-b", Instances: 4, IngressShare: 0},
		{ID: "payment", AZ: "az-c", Instances: 4, IngressShare: 0},
		{ID: "ledger", AZ: "az-c", Instances: 4, IngressShare: 0},
	}
	edges := []chaosguard.Edge{
		{ID: "e1", From: "gw", To: "order", Weight: 0.8},
		{ID: "e2", From: "api", To: "order", Weight: 0.7},
		{ID: "e3", From: "order", To: "inventory", Weight: 0.5},
		{ID: "e4", From: "order", To: "payment", Weight: 0.4},
		{ID: "e5", From: "payment", To: "ledger", Weight: 0.9},
	}
	topology, err := chaosguard.NewTopology(nodes, edges)
	if err != nil {
		t.Fatalf("NewTopology: %v", err)
	}
	return topology
}

func approxEqual(a, b float64) bool {
	return math.Abs(a-b) < 1e-9
}

func TestBlastRadiusNodePropagatesUpstream(t *testing.T) {
	topology := newTestTopology(t)

	radius, err := topology.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "inventory"},
	})
	if err != nil {
		t.Fatalf("BlastRadius: %v", err)
	}

	wantNodes := []string{"api", "gw", "inventory", "order"}
	if !reflect.DeepEqual(radius.AffectedNodes, wantNodes) {
		t.Fatalf("affected nodes = %v, want %v", radius.AffectedNodes, wantNodes)
	}
	if !reflect.DeepEqual(radius.AffectedAZs, []string{"az-a", "az-b"}) {
		t.Fatalf("affected AZs = %v", radius.AffectedAZs)
	}
	if radius.CrossAZCount != 2 {
		t.Fatalf("cross AZ count = %d, want 2", radius.CrossAZCount)
	}
	if radius.AffectedInstances != 22 || radius.TotalInstances != 30 {
		t.Fatalf("instances = %d/%d", radius.AffectedInstances, radius.TotalInstances)
	}
	if !approxEqual(radius.InstanceRatio, 22.0/30.0) {
		t.Fatalf("instance ratio = %v", radius.InstanceRatio)
	}
	// gw 0.6 * 0.8 * 0.5 + api 0.4 * 0.7 * 0.5.
	wantTraffic := 0.6*0.8*0.5 + 0.4*0.7*0.5
	if !approxEqual(radius.TrafficRatio, wantTraffic) {
		t.Fatalf("traffic ratio = %.6f, want %.6f", radius.TrafficRatio, wantTraffic)
	}
}

func TestBlastRadiusEdgeTargetDoesNotInflateCallerTraffic(t *testing.T) {
	topology := newTestTopology(t)

	radius, err := topology.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetEdge, NodeID: "order", EdgeTo: "inventory", EdgeID: "e3"},
	})
	if err != nil {
		t.Fatalf("BlastRadius: %v", err)
	}

	wantNodes := []string{"api", "gw", "inventory", "order"}
	if !reflect.DeepEqual(radius.AffectedNodes, wantNodes) {
		t.Fatalf("affected nodes = %v, want %v", radius.AffectedNodes, wantNodes)
	}
	// Only the faulted edge probability contributes; the caller is not fully lost.
	wantTraffic := 0.6*0.8*0.5 + 0.4*0.7*0.5
	if !approxEqual(radius.TrafficRatio, wantTraffic) {
		t.Fatalf("edge traffic ratio = %.6f, want %.6f", radius.TrafficRatio, wantTraffic)
	}
	if radius.TrafficRatio >= 1.0 {
		t.Fatalf("edge fault must not report full traffic loss, got %.4f", radius.TrafficRatio)
	}
}

func TestBlastRadiusAvailabilityZoneAndDeterminism(t *testing.T) {
	topology := newTestTopology(t)
	targets := []chaosguard.Target{{Kind: chaosguard.TargetAvailabilityZone, NodeID: "az-b"}}

	first, err := topology.BlastRadius(targets)
	if err != nil {
		t.Fatalf("first BlastRadius: %v", err)
	}
	second, err := topology.BlastRadius(targets)
	if err != nil {
		t.Fatalf("second BlastRadius: %v", err)
	}
	if !reflect.DeepEqual(first, second) {
		t.Fatalf("blast radius is not deterministic:\n%#v\n%#v", first, second)
	}
	if !reflect.DeepEqual(first.AffectedNodes, []string{"api", "gw", "inventory", "order"}) {
		t.Fatalf("AZ-b nodes = %v", first.AffectedNodes)
	}
	if !reflect.DeepEqual(first.AffectedAZs, []string{"az-a", "az-b"}) {
		t.Fatalf("AZ-b AZs = %v", first.AffectedAZs)
	}

	if _, err := topology.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "missing"},
	}); err == nil {
		t.Fatal("expected error for unknown node target")
	}
}

func TestProtectedBlacklist(t *testing.T) {
	topology := newTestTopology(t)
	protected := []chaosguard.ProtectedEntity{
		{Kind: chaosguard.TargetNode, NodeID: "ledger", Reason: "core ledger node"},
		{Kind: chaosguard.TargetEdge, NodeID: "payment", EdgeTo: "ledger", Reason: "core settlement edge"},
	}

	hits, err := topology.CheckProtected([]chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "ledger"},
		{Kind: chaosguard.TargetEdge, NodeID: "payment", EdgeTo: "ledger"},
		{Kind: chaosguard.TargetNode, NodeID: "inventory"},
	}, protected)
	if err != nil {
		t.Fatalf("CheckProtected: %v", err)
	}
	if len(hits) != 2 {
		t.Fatalf("hits = %d, want 2", len(hits))
	}
	if hits[0].Reason != "core ledger node" || hits[1].Reason != "core settlement edge" {
		t.Fatalf("unexpected hit order: %+v", hits)
	}

	ok, err := topology.CheckProtected([]chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "inventory"},
	}, protected)
	if err != nil {
		t.Fatalf("CheckProtected clean: %v", err)
	}
	if len(ok) != 0 {
		t.Fatalf("unexpected protected hits: %+v", ok)
	}

	if _, err := topology.CheckProtected(nil, nil); err != nil {
		t.Fatalf("empty checks should be allowed: %v", err)
	}
}

func TestCyclicTopologyTerminatesAndStaysDeterministic(t *testing.T) {
	nodes := []chaosguard.Node{
		{ID: "entry", AZ: "az-a", Instances: 2, IngressShare: 1},
		{ID: "svc-a", AZ: "az-b", Instances: 2},
		{ID: "svc-b", AZ: "az-c", Instances: 2},
	}
	edges := []chaosguard.Edge{
		{ID: "c1", From: "entry", To: "svc-a", Weight: 0.9},
		{ID: "c2", From: "svc-a", To: "svc-b", Weight: 0.8},
		{ID: "c3", From: "svc-b", To: "svc-a", Weight: 0.3},
	}
	cyclic, err := chaosguard.NewTopology(nodes, edges)
	if err != nil {
		t.Fatalf("NewTopology with cycle: %v", err)
	}

	first, err := cyclic.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "svc-b"},
	})
	if err != nil {
		t.Fatalf("cyclic BlastRadius: %v", err)
	}
	second, err := cyclic.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetNode, NodeID: "svc-b"},
	})
	if err != nil {
		t.Fatalf("repeat cyclic BlastRadius: %v", err)
	}
	if !reflect.DeepEqual(first, second) {
		t.Fatal("cyclic blast radius must be deterministic")
	}
	if !reflect.DeepEqual(first.AffectedNodes, []string{"entry", "svc-a", "svc-b"}) {
		t.Fatalf("cycle reachability = %v", first.AffectedNodes)
	}
	if first.CrossAZCount != 3 || first.InstanceRatio != 1.0 {
		t.Fatalf("cycle radius = %+v", first)
	}
	// entry -> svc-a (0.9) -> svc-b (0.8); the back-edge is cut by cycle
	// protection and must not inflate the path probability.
	if !approxEqual(first.TrafficRatio, 0.9*0.8) {
		t.Fatalf("cyclic path traffic = %v, want %.4f", first.TrafficRatio, 0.9*0.8)
	}
}

func TestPartialPathTrafficIsWeighted(t *testing.T) {
	topology := newTestTopology(t)
	radius, err := topology.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetEdge, NodeID: "order", EdgeTo: "payment", EdgeID: "e4"},
	})
	if err != nil {
		t.Fatalf("BlastRadius: %v", err)
	}
	// gw->order 0.8 * edge 0.4 * ingress 0.6; api->order 0.7 * edge 0.4 * ingress 0.4.
	want := 0.6*0.8*0.4 + 0.4*0.7*0.4
	if !approxEqual(radius.TrafficRatio, want) {
		t.Fatalf("weighted edge traffic = %.6f, want %.6f", radius.TrafficRatio, want)
	}
	if !reflect.DeepEqual(radius.AffectedNodes, []string{"api", "gw", "order", "payment"}) {
		t.Fatalf("edge affected nodes = %v", radius.AffectedNodes)
	}
}

func TestTopologyAccessorsAndValidation(t *testing.T) {
	topology := newTestTopology(t)
	if topology.TotalInstances() != 30 {
		t.Fatalf("total instances = %d", topology.TotalInstances())
	}
	if ids := topology.Nodes(); ids[0].ID != "api" || len(ids) != 6 {
		t.Fatalf("nodes = %+v", ids)
	}
	if edges := topology.Edges(); edges[0].ID != "e2" || len(edges) != 5 {
		t.Fatalf("edges = %+v", edges)
	}

	cases := []struct {
		name  string
		nodes []chaosguard.Node
		edges []chaosguard.Edge
	}{
		{"empty node id", []chaosguard.Node{{ID: ""}}, nil},
		{"duplicate node", []chaosguard.Node{{ID: "a"}, {ID: "a"}}, nil},
		{"negative instances", []chaosguard.Node{{ID: "a", Instances: -1}}, nil},
		{"bad ingress", []chaosguard.Node{{ID: "a", IngressShare: 1.5}}, nil},
		{"empty edge id", []chaosguard.Node{{ID: "a"}, {ID: "b"}}, []chaosguard.Edge{{From: "a", To: "b"}}},
		{"unknown source", nil, []chaosguard.Edge{{ID: "x", From: "a", To: "b"}}},
		{"bad weight", []chaosguard.Node{{ID: "a"}, {ID: "b"}}, []chaosguard.Edge{{ID: "x", From: "a", To: "b", Weight: 2}}},
		{"parallel edge",
			[]chaosguard.Node{{ID: "a"}, {ID: "b"}},
			[]chaosguard.Edge{
				{ID: "x", From: "a", To: "b"},
				{ID: "y", From: "a", To: "b"},
			}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := chaosguard.NewTopology(tc.nodes, tc.edges); err == nil {
				t.Fatal("expected construction error")
			}
		})
	}

	if _, err := topology.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetAvailabilityZone, NodeID: "no-such-az"},
	}); err == nil {
		t.Fatal("unknown AZ target must error")
	}
	if _, err := topology.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetEdge, NodeID: "gw", EdgeTo: "missing"},
	}); err == nil {
		t.Fatal("unknown edge target must error")
	}
	if _, err := topology.BlastRadius([]chaosguard.Target{
		{Kind: chaosguard.TargetKind(99)},
	}); err == nil {
		t.Fatal("unknown target kind must error")
	}

	// Protected edge lookup by explicit edge id, including unknown targets.
	protected := []chaosguard.ProtectedEntity{
		{Kind: chaosguard.TargetEdge, EdgeID: "e5", Reason: "id protected"},
		{Kind: chaosguard.TargetAvailabilityZone, NodeID: "az-c", Reason: "az protected"},
	}
	hits, err := topology.CheckProtected([]chaosguard.Target{
		{Kind: chaosguard.TargetEdge, EdgeID: "e5"},
		{Kind: chaosguard.TargetAvailabilityZone, NodeID: "az-c"},
	}, protected)
	if err != nil {
		t.Fatalf("CheckProtected: %v", err)
	}
	if len(hits) != 2 {
		t.Fatalf("hits = %+v", hits)
	}
	if _, err := topology.CheckProtected([]chaosguard.Target{
		{Kind: chaosguard.TargetAvailabilityZone, NodeID: "ghost"},
	}, protected); err == nil {
		t.Fatal("unknown AZ in protected check must error")
	}
}
