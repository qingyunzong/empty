package boundedhash_test

import (
	"errors"
	"fmt"
	"testing"

	boundedhash "prescreen.local/ps-517575c0b0"
)

func TestPreviewMigrationDoesNotMutateRouter(t *testing.T) {
	configs := hotspotNodes(4)
	router, err := boundedhash.NewRouterWithNodes(configs, boundedhash.WithVirtualNodesPerWeight(64))
	if err != nil {
		t.Fatal(err)
	}
	keys := make([]string, 20000)
	for i := range keys {
		keys[i] = fmt.Sprintf("preview-key-%06d", i)
	}
	addition := boundedhash.NodeConfig{ID: "preview-new", Zone: "z-new", Rack: "r-new", Weight: 1}

	report, err := router.PreviewMigration(keys, []boundedhash.NodeConfig{addition}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if report.Keys != len(keys) || report.Moved <= 0 {
		t.Fatalf("unexpected preview report: %+v", report)
	}
	if ratio := report.MigrationRatio; ratio < 0.15 || ratio > 0.25 {
		t.Fatalf("preview migration ratio=%.5f outside expected ~0.2", ratio)
	}
	if _, exists := router.GetNode("preview-new"); exists {
		t.Fatal("PreviewMigration mutated the router by adding the node")
	}
	if got := len(router.RingSnapshot().Entries); got != 4*64 {
		t.Fatalf("current ring entries=%d, want %d", got, 4*64)
	}
}

func TestStatsAndKeyMetrics(t *testing.T) {
	router, err := boundedhash.NewRouterWithNodes(hotspotNodes(3), boundedhash.WithVirtualNodesPerWeight(64))
	if err != nil {
		t.Fatal(err)
	}

	first, err := router.Route("stats-hot-key")
	if err != nil {
		t.Fatal(err)
	}
	second, err := router.Route("stats-hot-key")
	if err != nil {
		first.Release()
		t.Fatal(err)
	}

	stats := router.Stats()
	if stats.TotalLoad != 2 || stats.NodeCount != 3 || len(stats.Nodes) != 3 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
	for _, node := range stats.Nodes {
		if node.Capacity < 1 {
			t.Fatalf("node %s capacity=%d", node.ID, node.Capacity)
		}
		if node.VirtualNodes != 64 {
			t.Fatalf("node %s vnodes=%d", node.ID, node.VirtualNodes)
		}
	}
	hot := router.HotKeys(2, 10)
	if len(hot) != 1 || hot[0].Key != "stats-hot-key" || hot[0].ActiveLoad != 2 {
		t.Fatalf("HotKeys = %+v", hot)
	}
	top := router.TopKeys(1)
	if len(top) != 1 || top[0].RequestCount != 2 {
		t.Fatalf("TopKeys = %+v", top)
	}

	first.Release()
	second.Release()
	assertZeroLoad(t, router)
}

func TestLifecycleAndPolicyValidation(t *testing.T) {
	router, err := boundedhash.NewRouter(boundedhash.WithVirtualNodesPerWeight(32))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := router.Route("any"); !errors.Is(err, boundedhash.ErrNoNodes) {
		t.Fatalf("Route empty error=%v, want ErrNoNodes", err)
	}
	if _, err := router.RouteReplicas("any", 2); !errors.Is(err, boundedhash.ErrNoNodes) {
		t.Fatalf("RouteReplicas empty error=%v, want ErrNoNodes", err)
	}
	if err := router.DrainNode("missing"); !errors.Is(err, boundedhash.ErrNodeNotFound) {
		t.Fatalf("Drain missing error=%v", err)
	}
	if err := router.RemoveNode("missing"); !errors.Is(err, boundedhash.ErrNodeNotFound) {
		t.Fatalf("Remove missing error=%v", err)
	}

	node, err := router.AddNode(boundedhash.NodeConfig{ID: "lifecycle", Weight: 2})
	if err != nil {
		t.Fatal(err)
	}
	if err := router.DrainNode(node.ID()); err != nil {
		t.Fatal(err)
	}
	if !node.Draining() {
		t.Fatal("node should be draining")
	}
	if err := router.UndrainNode(node.ID()); err != nil {
		t.Fatal(err)
	}
	if node.Draining() {
		t.Fatal("node should be accepting after Undrain")
	}

	_, err = router.RouteReplicas("bad-count", 0)
	if !errors.Is(err, boundedhash.ErrInvalidReplicaCount) {
		t.Fatalf("zero replicas error=%v", err)
	}
	_, err = router.RouteReplicas("bad-domains", 2, boundedhash.WithMinimumZones(3))
	if !errors.Is(err, boundedhash.ErrInvalidReplicaCount) {
		t.Fatalf("impossible domain policy error=%v", err)
	}
}
