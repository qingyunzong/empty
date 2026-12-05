package boundedhash_test

import (
	"fmt"
	"testing"

	boundedhash "prescreen.local/ps-517575c0b0"
)

func newBenchmarkRouter(b *testing.B, nodes int) *boundedhash.Router {
	b.Helper()
	configs := make([]boundedhash.NodeConfig, 0, nodes)
	for i := 0; i < nodes; i++ {
		configs = append(configs, boundedhash.NodeConfig{
			ID:     boundedhash.NodeID(fmt.Sprintf("bench-node-%02d", i)),
			Zone:   boundedhash.Zone(fmt.Sprintf("bench-zone-%02d", i)),
			Rack:   boundedhash.Rack(fmt.Sprintf("bench-rack-%02d", i)),
			Weight: 1,
		})
	}
	router, err := boundedhash.NewRouterWithNodes(configs, boundedhash.WithVirtualNodesPerWeight(128))
	if err != nil {
		b.Fatal(err)
	}
	return router
}

func BenchmarkRouteDistinctKeys(b *testing.B) {
	router := newBenchmarkRouter(b, 8)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := fmt.Sprintf("bench-key-%d", i%4096)
		lease, err := router.Route(key)
		if err != nil {
			b.Fatal(err)
		}
		lease.Release()
	}
}

func BenchmarkRouteParallel(b *testing.B) {
	router := newBenchmarkRouter(b, 8)
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			key := fmt.Sprintf("bench-parallel-key-%d", i%1024)
			lease, err := router.Route(key)
			if err != nil {
				b.Fatal(err)
			}
			lease.Release()
			i++
		}
	})
}

func BenchmarkRouteReplicas(b *testing.B) {
	router := newBenchmarkRouter(b, 8)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := fmt.Sprintf("bench-replica-key-%d", i%4096)
		set, err := router.RouteReplicas(key, 3, boundedhash.WithFaultDomainIsolation())
		if err != nil {
			b.Fatal(err)
		}
		set.Release()
	}
}
