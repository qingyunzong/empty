package babel

import (
	"testing"
	"time"
)

func TestHelloSlidingWindowRxCost(t *testing.T) {
	base := time.Unix(1000, 0)
	h := NewHelloHistory(4)
	h.Reset(base, 4)
	if ok := h.Observe(base, 1, time.Second); !ok {
		t.Fatal("first Hello ignored")
	}
	if got := h.RxCost(base); got != 256 {
		t.Fatalf("initial rxcost = %d, want 256", got)
	}
	if ok := h.Observe(base.Add(time.Second), 2, time.Second); !ok {
		t.Fatal("next Hello ignored")
	}
	if got := h.RxCost(base.Add(time.Second)); got != 256 {
		t.Fatalf("lossless rxcost = %d, want 256", got)
	}
	if ok := h.Observe(base.Add(2*time.Second), 4, time.Second); !ok {
		t.Fatal("Hello after gap ignored")
	}
	if got := h.RxCost(base.Add(2 * time.Second)); got <= 256 || got >= Infinity {
		t.Fatalf("rxcost after loss = %d, want finite > 256", got)
	}
	if ok := h.Observe(base.Add(3*time.Second), 4, time.Second); ok {
		t.Fatal("duplicate Hello accepted")
	}
}

func TestHelloWindowExpiresToInfinity(t *testing.T) {
	base := time.Unix(2000, 0)
	h := NewHelloHistory(3)
	h.Reset(base, 3)
	h.Observe(base, 1, time.Second)
	h.Observe(base.Add(time.Second), 2, time.Second)
	got := h.RxCost(base.Add(time.Second))
	if got != 256 {
		t.Fatalf("lossless rxcost = %d", got)
	}
	if got := h.RxCost(base.Add(10 * time.Second)); got != Infinity {
		t.Fatalf("expired rxcost = %d, want infinity", got)
	}
}

func TestHelloSequenceWraparound(t *testing.T) {
	base := time.Unix(3000, 0)
	h := NewHelloHistory(8)
	h.Reset(base, 8)
	if ok := h.Observe(base, 0xffff, time.Second); !ok {
		t.Fatal("pre-wrap Hello ignored")
	}
	if ok := h.Observe(base.Add(time.Second), 0, time.Second); !ok {
		t.Fatal("wrapped Hello ignored")
	}
	if h.LastSeq != 0 {
		t.Fatalf("last seq = %d, want 0", h.LastSeq)
	}
}

func TestNeighborTableBidirectionalCostAndIHUExpiry(t *testing.T) {
	base := time.Unix(4000, 0)
	addr := mustAddr(t, "192.0.2.10")
	peerID := RouterID{7, 7, 7, 7, 7, 7, 7, 7}
	nt := NewNeighborTable(NeighborConfig{HelloWindow: 4, IHUHoldFactor: 2})
	n, ok := nt.ObserveHello(base, addr, peerID, Hello{SeqNo: 10, Interval: 100}, false)
	if !ok {
		t.Fatal("Hello not accepted")
	}
	if n.RxCost(base) != 256 {
		t.Fatalf("rxcost = %d, want 256", n.RxCost(base))
	}
	if n.TxCostNow(base) != Infinity {
		t.Fatal("txcost must be infinite before an IHU")
	}
	ihu := IHU{AE: AEIPv4, RxCost: 900, Interval: 100, Address: addr}
	if _, err := nt.ObserveIHU(base.Add(time.Second), addr, ihu); err != nil {
		t.Fatalf("IHU: %v", err)
	}
	if got := n.Cost(base.Add(time.Second)); got != 900 {
		t.Fatalf("link cost = %d, want 900", got)
	}
	if got := n.Cost(base.Add(4 * time.Second)); got != Infinity {
		t.Fatalf("expired IHU cost = %d, want infinity", got)
	}
}

func TestNeighborTableSeparatesUnicastAndMulticastSeqnos(t *testing.T) {
	base := time.Unix(5000, 0)
	addr := mustAddr(t, "2001:db8::10")
	nt := NewNeighborTable(NeighborConfig{HelloWindow: 8})
	n, ok := nt.ObserveHello(base, addr, RouterID{1}, Hello{Flags: HelloUnicastFlag, SeqNo: 40, Interval: 100}, true)
	if !ok || n.UnicastHelloSeq != 40 {
		t.Fatal("unicast Hello not tracked")
	}
	nt.ObserveHello(base, addr, RouterID{1}, Hello{SeqNo: 3, Interval: 100}, false)
	if n.MulticastHelloSeq != 3 {
		t.Fatalf("multicast seq = %d, want 3", n.MulticastHelloSeq)
	}
}
