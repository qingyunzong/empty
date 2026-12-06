package babel

import (
	"net/netip"
	"testing"
	"time"
)

func TestRouterSelectsOnlyStrictlyFeasibleRoutes(t *testing.T) {
	prefix := mustPrefix(t, "172.16.0.0/16")
	sourceID := RouterID{0x51}
	localAddr := mustAddr(t, "192.0.2.9")
	peerA := mustAddr(t, "192.0.2.10")
	peerB := mustAddr(t, "192.0.2.11")
	now := time.Unix(7000, 0)
	r := NewRouter(localAddr, RouterID{0x99}, RouterConfig{})
	r.ApplyLinkCost(now, peerA, 256)
	r.ApplyLinkCost(now, peerB, 256)

	apply := func(from netip.Addr, seq SeqNo, metric uint16) ApplyResult {
		t.Helper()
		res, err := r.ApplyUpdate(now, from, Update{
			AE: AEIPv4, Flags: UpdatePrefixFlag, Prefix: prefix,
			Interval: 1000, SeqNo: seq, Metric: metric,
			RouterID: sourceID, HasRouterID: true,
		})
		if err != nil {
			t.Fatalf("apply update: %v", err)
		}
		return res
	}

	apply(peerA, 1, 10)
	if route, ok := r.SelectedRoute(prefix); !ok || route.Neighbor != peerA {
		t.Fatalf("initial selected route = %+v/%v", route, ok)
	}
	apply(peerB, 1, 9)
	if route, _ := r.SelectedRoute(prefix); route.Neighbor != peerB || route.Cost != 256+9 {
		t.Fatalf("strictly lower metric did not win: %+v", route)
	}
	apply(peerA, 1, 8)
	if route, _ := r.SelectedRoute(prefix); route.Neighbor != peerA || route.Cost != 256+8 {
		t.Fatalf("lower metric did not win: %+v", route)
	}
	if res := apply(peerB, 1, 10); res.Feasible {
		t.Fatal("same-seq no-better-metric update accepted")
	}
	if route, _ := r.SelectedRoute(prefix); route.Neighbor != peerA {
		t.Fatalf("infeasible update disturbed selection: %+v", route)
	}
	if res := apply(peerA, 0, 0); res.Feasible {
		t.Fatal("older seqno accepted")
	}
	if res := apply(peerB, 2, 100); !res.Feasible {
		t.Fatal("newer seqno rejected")
	}
	if route, _ := r.SelectedRoute(prefix); route.Neighbor != peerB || route.SeqNo != 2 {
		t.Fatalf("newseq route not selected: %+v", route)
	}

	r.ApplyLinkCost(now, peerB, Infinity)
	r.RecomputeAll(now)
	if _, ok := r.SelectedRoute(prefix); ok {
		t.Fatal("route selected after all alternatives became infeasible")
	}
	starved := r.Starved[prefix]
	if starved == nil || starved.RouterID != sourceID || starved.SeqNo != 3 {
		t.Fatalf("starvation = %+v, want source seq 3", starved)
	}
}
