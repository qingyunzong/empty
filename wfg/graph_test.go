package wfg_test

import (
	"reflect"
	"testing"

	"prescreen.local/ps-db91cd2230/wfg"
)

func assertCycleClosed(t *testing.T, g *wfg.Graph, cycle []wfg.ID) {
	t.Helper()
	if len(cycle) < 1 {
		t.Fatalf("expected a cycle, got nil")
	}
	adj := g.Adjacency()
	for i, node := range cycle {
		next := cycle[(i+1)%len(cycle)]
		found := false
		for _, to := range adj[node] {
			if to == next {
				found = true
				break
			}
		}
		if !found {
			t.Fatalf("cycle %v is not closed: missing edge %s -> %s (adj=%v)", cycle, node, next, adj)
		}
	}
}

func TestDetectCycleTwoNodes(t *testing.T) {
	g := wfg.New()
	g.AddEdge("T1", "T2")
	g.AddEdge("T2", "T1")
	cycle := g.Cycle()
	if len(cycle) != 2 {
		t.Fatalf("expected 2-node cycle, got %v", cycle)
	}
	assertCycleClosed(t, g, cycle)
}

func TestDetectCycleThreeNodes(t *testing.T) {
	g := wfg.New()
	g.AddEdge("a", "b")
	g.AddEdge("b", "c")
	g.AddEdge("c", "a")
	cycle := g.Cycle()
	if len(cycle) != 3 {
		t.Fatalf("expected 3-node cycle, got %v", cycle)
	}
	assertCycleClosed(t, g, cycle)
}

func TestAcyclicDAG(t *testing.T) {
	g := wfg.New()
	g.AddEdge("root", "a")
	g.AddEdge("root", "b")
	g.AddEdge("a", "c")
	g.AddEdge("b", "c")
	if cycle := g.Cycle(); cycle != nil {
		t.Fatalf("expected no cycle in DAG, got %v", cycle)
	}
}

func TestSelfLoop(t *testing.T) {
	g := wfg.New()
	g.AddEdge("T1", "T1")
	cycle := g.Cycle()
	if !reflect.DeepEqual(cycle, []wfg.ID{"T1"}) {
		t.Fatalf("expected self-loop cycle [T1], got %v", cycle)
	}
}

func TestDeleteNodeBreaksCycle(t *testing.T) {
	g := wfg.New()
	g.AddEdge("T1", "T2")
	g.AddEdge("T2", "T1")
	g.DeleteNode("T2")
	if g.HasCycle() {
		t.Fatalf("cycle should be gone after deleting T2: %v", g.Cycle())
	}
}

func TestDetectCyclePureAdjacency(t *testing.T) {
	adj := map[wfg.ID][]wfg.ID{
		"x": {"y"},
		"y": {"z"},
		"z": {"x"},
	}
	cycle := wfg.DetectCycle(adj)
	if len(cycle) != 3 {
		t.Fatalf("expected cycle of length 3, got %v", cycle)
	}
}
