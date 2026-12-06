package babel

import (
	"net/netip"
	"testing"
	"time"
)

func TestSequenceNumberWraparound(t *testing.T) {
	if !SeqNoLess(0xffff, 0) {
		t.Fatal("65535 must be less than 0 modulo 2^16")
	}
	if SeqNoLess(0, 0xffff) {
		t.Fatal("0 must not be less than 65535")
	}
	if !SeqNoGreater(0, 0xffff) {
		t.Fatal("0 must be greater than 65535")
	}
	if got := SeqNoAdd(0xffff, 1); got != 0 {
		t.Fatalf("0xffff+1 = %d, want 0", got)
	}
	if got := SeqNoAdd(2, -3); got != 0xffff {
		t.Fatalf("2-3 = %d, want 65535", got)
	}
	if SeqNoLess(0, 0x8000) || SeqNoGreater(0, 0x8000) {
		t.Fatal("half-space comparison must be ambiguous")
	}
}

func TestDistanceOrderingAndStrictFeasibility(t *testing.T) {
	fd := Distance{SeqNo: 0xfffe, Metric: 5}
	if !fd.Feasible(Distance{SeqNo: 0xffff, Metric: 500}) {
		t.Fatal("strictly newer seqno must be feasible even with worse metric")
	}
	if !fd.Feasible(Distance{SeqNo: 0xfffe, Metric: 4}) {
		t.Fatal("same seqno and smaller metric must be feasible")
	}
	if fd.Feasible(Distance{SeqNo: 0xfffe, Metric: 5}) {
		t.Fatal("same seqno and equal metric must not be feasible")
	}
	if fd.Feasible(Distance{SeqNo: 0xfffd, Metric: 1}) {
		t.Fatal("older seqno must never be feasible")
	}
	if !(Distance{SeqNo: 0, Metric: 1000}).Better(Distance{SeqNo: 0xffff, Metric: 1}) {
		t.Fatal("wrapped newer seqno must be better despite larger metric")
	}
}

func TestSourceTableApplyAcrossWrap(t *testing.T) {
	prefix := mustPrefix(t, "10.10.0.0/16")
	id := RouterID{1}
	st := NewSourceTable()
	now := time.Unix(1, 0)

	feasible, src := st.Accept(prefix, id, 0xffff, 10, now)
	if !feasible || src == nil {
		t.Fatal("first source advertisement rejected")
	}
	feasible, _ = st.Accept(prefix, id, 0, 50, now.Add(time.Second))
	if !feasible {
		t.Fatal("seqno wrap to 0 must satisfy strict feasibility")
	}
	fd, ok := st.Feasibility(prefix, id)
	if !ok || fd != (Distance{SeqNo: 0, Metric: 50}) {
		t.Fatalf("feasibility = %+v/%v, want (0,50)", fd, ok)
	}
	if feasible, _ = st.Accept(prefix, id, 0, 60, now); feasible {
		t.Fatal("same seqno with larger metric accepted")
	}
	if feasible, _ = st.Accept(prefix, id, 0, 40, now); !feasible {
		t.Fatal("same seqno with strictly smaller metric rejected")
	}
	if feasible, _ = st.Accept(prefix, id, 0xffff, 1, now); feasible {
		t.Fatal("older wrapped seqno accepted")
	}
	if !st.IsRouteFeasible(prefix, id, 0, 39) {
		t.Fatal("same-seq route better than FD must be feasible")
	}
	if !st.IsRouteFeasible(prefix, id, 0, 40) {
		t.Fatal("route at exact FD must be selectable")
	}
	if st.IsRouteFeasible(prefix, id, 0, 41) {
		t.Fatal("same-seq route worse than FD must not be selectable")
	}
}

func TestFeasibilityUsesPrefixAndRouterIDIndependently(t *testing.T) {
	p := mustPrefix(t, "192.0.2.0/24")
	a := RouterID{1}
	b := RouterID{2}
	st := NewSourceTable()
	now := time.Now()
	if ok, _ := st.Accept(p, a, 1, 1, now); !ok {
		t.Fatal("source A rejected")
	}
	if ok, _ := st.Accept(p, b, 1, 1, now); !ok {
		t.Fatal("independent source B rejected")
	}
	if fd, ok := st.Feasibility(netip.MustParsePrefix("192.0.2.0/25"), a); ok {
		t.Fatalf("different prefix unexpectedly matched: %+v", fd)
	}
}

func TestSeqNoRequestCacheSuppressesReplaysAcrossWrap(t *testing.T) {
	prefix := mustPrefix(t, "10.40.0.0/16")
	id := RouterID{4}
	now := time.Unix(10, 0)
	cache := NewSeqNoRequestCache(5*time.Second, 8)
	req := SeqNoRequest{AE: AEIPv4, Prefix: prefix, RouterID: id, SeqNo: 0xffff, HopCount: 8}
	if cache.Redundant(now, req) {
		t.Fatal("fresh request reported redundant")
	}
	cache.Mark(now, req)
	if !cache.Redundant(now, req) {
		t.Fatal("exact replay not suppressed")
	}
	req.SeqNo = 0
	if cache.Redundant(now, req) {
		t.Fatal("wrapped-newer request incorrectly suppressed")
	}
	cache.Mark(now, req)
	if !cache.Redundant(now, req) {
		t.Fatal("wrapped request replay not suppressed")
	}
	if cache.Redundant(now.Add(6*time.Second), req) {
		t.Fatal("expired cache entry still suppresses")
	}
}
