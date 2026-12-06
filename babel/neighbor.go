package babel

import (
	"fmt"
	"net/netip"
	"sort"
	"time"
)

// NeighborConfig controls local link-quality estimation.  The defaults match
// the kind of values suggested by RFC 8966 Appendix B for wireless links.
type NeighborConfig struct {
	HelloWindow     int
	HelloInterval   time.Duration
	IHUHoldFactor   float64
	MissingCostBase uint16
}

func (c NeighborConfig) withDefaults() NeighborConfig {
	if c.HelloWindow <= 0 {
		c.HelloWindow = 16
	}
	if c.HelloInterval <= 0 {
		c.HelloInterval = time.Second
	}
	if c.IHUHoldFactor <= 0 {
		c.IHUHoldFactor = 3.5
	}
	if c.MissingCostBase == 0 {
		c.MissingCostBase = 256
	}
	return c
}

// HelloHistory is a sliding window of received/missing scheduled Hellos.  The
// tracker is optimistic when a neighbour is first discovered (all slots are
// filled) and grows progressively worse as Hellos are missed or expire.
type HelloHistory struct {
	Window   int
	BaseCost uint16
	Slots    []bool
	LastSeq  SeqNo
	LastSeen time.Time
	Interval time.Duration
	Started  bool
}

// NewHelloHistory creates a history with the given positive window size.
func NewHelloHistory(window int) *HelloHistory {
	if window <= 0 {
		window = 16
	}
	return &HelloHistory{Window: window, BaseCost: 256}
}

// Reset starts a new history at the given time.
func (h *HelloHistory) Reset(now time.Time, window int) {
	if window <= 0 {
		window = 16
	}
	h.Window = window
	h.Slots = make([]bool, window)
	for i := range h.Slots {
		h.Slots[i] = true
	}
	h.LastSeen = now
	h.Interval = 0
	h.Started = false
}

func (h *HelloHistory) ensure() {
	if h.Window <= 0 {
		h.Window = 16
	}
	if len(h.Slots) != h.Window {
		slots := make([]bool, h.Window)
		for i := range slots {
			slots[i] = true
		}
		copy(slots, h.Slots)
		h.Slots = slots
	}
	if h.BaseCost == 0 {
		h.BaseCost = 256
	}
}

func (h *HelloHistory) shift(missing int) {
	if missing <= 0 {
		return
	}
	if missing >= len(h.Slots) {
		for i := range h.Slots {
			h.Slots[i] = false
		}
		return
	}
	copy(h.Slots, h.Slots[missing:])
	for i := len(h.Slots) - missing; i < len(h.Slots); i++ {
		h.Slots[i] = false
	}
}

// Observe records a scheduled Hello.  It returns false for duplicate or
// implausibly old sequence numbers.
func (h *HelloHistory) Observe(now time.Time, seq SeqNo, interval time.Duration) bool {
	h.ensure()
	if interval <= 0 {
		interval = h.Interval
	}
	if !h.Started {
		for i := range h.Slots {
			h.Slots[i] = true
		}
		h.Slots[len(h.Slots)-1] = true
		h.LastSeq = seq
		h.LastSeen = now
		h.Interval = interval
		h.Started = true
		return true
	}
	d := uint16(seq - h.LastSeq)
	if d == 0 || d >= seqNoHalf {
		return false
	}
	h.Expire(now)
	steps := int(d)
	if steps > len(h.Slots) {
		steps = len(h.Slots)
	}
	h.shift(steps)
	h.Slots[len(h.Slots)-1] = true
	h.LastSeq = seq
	h.LastSeen = now
	if interval > 0 {
		h.Interval = interval
	}
	return true
}

// Expire advances the window for missed Hello deadlines.  It does not change
// the sequence-number bookkeeping.
func (h *HelloHistory) Expire(now time.Time) {
	h.ensure()
	if !h.Started || h.Interval <= 0 || now.Before(h.LastSeen) {
		return
	}
	deadline := h.LastSeen.Add(h.Interval + h.Interval/2)
	if now.Before(deadline) {
		return
	}
	steps := int(now.Sub(deadline)/h.Interval) + 1
	if steps > len(h.Slots) {
		steps = len(h.Slots)
	}
	h.shift(steps)
	h.LastSeen = deadline.Add(time.Duration(steps-1) * h.Interval)
}

// Received returns the number of received Hellos represented in the window.
func (h *HelloHistory) Received() int {
	h.ensure()
	n := 0
	for _, ok := range h.Slots {
		if ok {
			n++
		}
	}
	return n
}

// RxCost computes a reception cost in [256,65535], or infinity when no Hello
// remains in the window.
func (h *HelloHistory) RxCost(now time.Time) uint16 {
	h.Expire(now)
	h.ensure()
	received := h.Received()
	if received == 0 {
		return Infinity
	}
	base := uint32(h.BaseCost)
	if base == 0 {
		base = 256
	}
	cost := base * uint32(len(h.Slots)) / uint32(received)
	if cost < base {
		cost = base
	}
	if cost > uint32(Infinity) {
		cost = uint32(Infinity)
	}
	return uint16(cost)
}

// Neighbor is an entry in the neighbour table.
type Neighbor struct {
	Address     netip.Addr
	RouterID    RouterID
	HasRouterID bool

	Hello        HelloHistory
	UnicastHello HelloHistory

	RxCostNow   uint16
	TxCost      uint16
	IHUInterval time.Duration
	IHUDeadline time.Time
	HasIHU      bool

	MulticastHelloSeq SeqNo
	UnicastHelloSeq   SeqNo
	LastHelloAt       time.Time
	LastIHUAt         time.Time
}

// RxCost returns the current reception cost.
func (n *Neighbor) RxCost(now time.Time) uint16 {
	mcast := n.Hello.RxCost(now)
	ucast := n.UnicastHello.RxCost(now)
	if n.UnicastHello.Started {
		if n.Hello.Started {
			if mcast > ucast {
				return mcast
			}
			return ucast
		}
		return ucast
	}
	return mcast
}

// TxCostNow returns the sender-reported reception cost, or infinity if its IHU
// hold timer has expired.
func (n *Neighbor) TxCostNow(now time.Time) uint16 {
	if !n.HasIHU || now.After(n.IHUDeadline) {
		return Infinity
	}
	return n.TxCost
}

// Cost combines rxcost and txcost.  RFC 8966 permits local policy, subject to
// the requirement that a finite cost requires both directions to be finite.
// max(rxcost,txcost) is the standard ETX-style choice.
func (n *Neighbor) Cost(now time.Time) uint16 {
	rx := n.RxCost(now)
	tx := n.TxCostNow(now)
	if rx == Infinity || tx == Infinity {
		return Infinity
	}
	if rx > tx {
		return rx
	}
	return tx
}

// NeighborTable indexes neighbours by link-local/source address.
type NeighborTable struct {
	Config NeighborConfig
	Items  map[netip.Addr]*Neighbor
}

// NewNeighborTable creates an empty neighbour table.
func NewNeighborTable(cfg NeighborConfig) *NeighborTable {
	return &NeighborTable{Config: cfg.withDefaults(), Items: make(map[netip.Addr]*Neighbor)}
}

// Get returns the neighbour for address, if present.
func (t *NeighborTable) Get(addr netip.Addr) *Neighbor {
	if t == nil || !addr.IsValid() {
		return nil
	}
	return t.Items[addr]
}

// Touch returns an existing neighbour or creates an optimistic new entry.
func (t *NeighborTable) Touch(now time.Time, addr netip.Addr) *Neighbor {
	if t.Items == nil {
		t.Items = make(map[netip.Addr]*Neighbor)
	}
	if n := t.Items[addr]; n != nil {
		return n
	}
	n := &Neighbor{
		Address:      addr,
		Hello:        HelloHistory{Window: t.Config.HelloWindow, BaseCost: t.Config.MissingCostBase},
		UnicastHello: HelloHistory{Window: t.Config.HelloWindow, BaseCost: t.Config.MissingCostBase},
		TxCost:       Infinity,
	}
	n.Hello.Reset(now, t.Config.HelloWindow)
	n.UnicastHello.Reset(now, t.Config.HelloWindow)
	t.Items[addr] = n
	return n
}

// ObserveHello updates the Hello sliding window for a neighbour.
func (t *NeighborTable) ObserveHello(now time.Time, addr netip.Addr, id RouterID, h Hello, unicast bool) (*Neighbor, bool) {
	n := t.Touch(now, addr)
	n.LastHelloAt = now
	if !id.IsZero() {
		n.RouterID = id
		n.HasRouterID = true
	}
	interval := CentisecondsToDuration(h.Interval)
	if interval <= 0 {
		interval = t.Config.HelloInterval
	}
	if unicast {
		ok := n.UnicastHello.Observe(now, h.SeqNo, interval)
		n.UnicastHelloSeq = h.SeqNo
		n.RxCostNow = n.RxCost(now)
		return n, ok
	}
	ok := n.Hello.Observe(now, h.SeqNo, interval)
	n.MulticastHelloSeq = h.SeqNo
	n.RxCostNow = n.Hello.RxCost(now)
	return n, ok
}

// ObserveIHU updates the sender-reported txcost and the IHU hold timer.
func (t *NeighborTable) ObserveIHU(now time.Time, addr netip.Addr, ihu IHU) (*Neighbor, error) {
	if ihu.AE == AEIPv4ViaIPv6 || (ihu.AE != 0 && ihu.AE.AddrBits() == 0) {
		return nil, fmt.Errorf("babel: invalid IHU address encoding")
	}
	n := t.Touch(now, addr)
	if ihu.Address.IsValid() && ihu.Address != addr {
		n.Address = addr
	}
	interval := CentisecondsToDuration(ihu.Interval)
	if interval <= 0 {
		interval = t.Config.HelloInterval
	}
	n.TxCost = ihu.RxCost
	n.IHUInterval = interval
	n.IHUDeadline = now.Add(time.Duration(t.Config.IHUHoldFactor * float64(interval)))
	n.HasIHU = true
	n.LastIHUAt = now
	return n, nil
}

// Expire refreshes all link costs at time now.
func (t *NeighborTable) Expire(now time.Time) {
	for _, n := range t.Items {
		n.Hello.Expire(now)
		n.UnicastHello.Expire(now)
		n.RxCostNow = n.RxCost(now)
	}
}

// List returns neighbours in deterministic address order.
func (t *NeighborTable) List() []*Neighbor {
	items := make([]*Neighbor, 0, len(t.Items))
	for _, n := range t.Items {
		items = append(items, n)
	}
	sort.Slice(items, func(i, j int) bool { return items[i].Address.Compare(items[j].Address) < 0 })
	return items
}
