package babel

import (
	"fmt"
	"net/netip"
	"testing"
	"time"
)

type simEvent struct {
	from    netip.Addr
	to      netip.Addr
	updates []Update
}

type simMesh struct {
	t      *testing.T
	prefix netip.Prefix
	now    time.Time

	routers   map[netip.Addr]*Router
	adj       map[netip.Addr][]netip.Addr
	costs     map[[2]netip.Addr]uint16
	queue     []simEvent
	delivered int
}

func newSimMesh(t *testing.T, prefix netip.Prefix, addrs ...netip.Addr) *simMesh {
	t.Helper()
	mesh := &simMesh{
		t:       t,
		prefix:  prefix,
		now:     time.Unix(10000, 0),
		routers: make(map[netip.Addr]*Router),
		adj:     make(map[netip.Addr][]netip.Addr),
		costs:   make(map[[2]netip.Addr]uint16),
	}
	for i, addr := range addrs {
		var id RouterID
		for j := range id {
			id[j] = byte(i + 1)
		}
		r := NewRouter(addr, id, RouterConfig{
			NeighborConfig:        NeighborConfig{HelloWindow: 8, HelloInterval: time.Second, IHUHoldFactor: 3.5},
			RouteHoldFactor:       3.5,
			DefaultUpdateInterval: 10000,
		})
		mesh.routers[addr] = r
	}
	return mesh
}

func (m *simMesh) router(addr string) *Router {
	m.t.Helper()
	a := mustAddr(m.t, addr)
	r := m.routers[a]
	if r == nil {
		m.t.Fatalf("no router %s", addr)
	}
	return r
}

func (m *simMesh) addr(s string) netip.Addr {
	m.t.Helper()
	return mustAddr(m.t, s)
}

func (m *simMesh) addLink(aAddr, bAddr string, cost uint16) {
	m.t.Helper()
	a := m.addr(aAddr)
	b := m.addr(bAddr)
	if _, ok := m.routers[a]; !ok {
		m.t.Fatalf("unknown router %s", aAddr)
	}
	if _, ok := m.routers[b]; !ok {
		m.t.Fatalf("unknown router %s", bAddr)
	}
	m.adj[a] = append(m.adj[a], b)
	m.adj[b] = append(m.adj[b], a)
	m.setCost(a, b, cost, false)
}

func (m *simMesh) setLink(aAddr, bAddr string, cost uint16) {
	m.t.Helper()
	a := m.addr(aAddr)
	b := m.addr(bAddr)
	m.setCost(a, b, cost, true)
	m.enqueueAllFrom(a)
	m.enqueueAllFrom(b)
}

func (m *simMesh) setCost(a, b netip.Addr, cost uint16, recompute bool) {
	m.costs[[2]netip.Addr{a, b}] = cost
	m.costs[[2]netip.Addr{b, a}] = cost
	ra := m.routers[a]
	rb := m.routers[b]
	ra.ApplyLinkCost(m.now, b, cost)
	rb.ApplyLinkCost(m.now, a, cost)
	if recompute {
		ra.RecomputeAll(m.now)
		rb.RecomputeAll(m.now)
	}
}

func (m *simMesh) cost(a, b netip.Addr) uint16 {
	if c, ok := m.costs[[2]netip.Addr{a, b}]; ok {
		return c
	}
	return Infinity
}

func (m *simMesh) enqueueAllFrom(addr netip.Addr) {
	updates := m.routers[addr].Advertisements(m.now)
	if len(updates) == 0 {
		return
	}
	for _, peer := range m.adj[addr] {
		if m.cost(addr, peer) == Infinity {
			continue
		}
		m.queue = append(m.queue, simEvent{from: addr, to: peer, updates: append([]Update(nil), updates...)})
	}
}

func (m *simMesh) enqueueAll() {
	for _, router := range m.routers {
		m.enqueueAllFrom(router.Address)
	}
}

func (m *simMesh) flush() {
	m.t.Helper()
	for len(m.queue) > 0 {
		if m.delivered > 20000 {
			m.t.Fatalf("simulation did not converge after %d deliveries", m.delivered)
		}
		ev := m.queue[0]
		m.queue = m.queue[1:]
		if m.cost(ev.from, ev.to) == Infinity {
			continue
		}
		m.now = m.now.Add(time.Millisecond)
		for _, update := range ev.updates {
			m.deliver(ev.from, ev.to, update)
		}
	}
}

func (m *simMesh) deliver(from, to netip.Addr, update Update) {
	m.t.Helper()
	update.Flags |= UpdatePrefixFlag
	update.Omitted = 0
	if !update.HasRouterID {
		m.t.Fatalf("test update has no router-id")
	}
	packet := &Packet{TLVs: []TLV{
		RouterIDTLV{RouterID: update.RouterID},
		update,
	}}
	wire, err := Encode(packet)
	if err != nil {
		m.t.Fatalf("encode update %+v: %v", update, err)
	}
	decoded, err := Decode(wire, from)
	if err != nil {
		m.t.Fatalf("decode update packet: %v", err)
	}
	var got Update
	found := false
	for _, tlv := range decoded.TLVs {
		if u, ok := tlv.(Update); ok {
			got = u
			found = true
		}
	}
	if !found {
		m.t.Fatal("decoded packet has no Update")
	}
	target := m.routers[to]
	result, err := target.ApplyUpdate(m.now, from, got)
	if err != nil {
		m.t.Fatalf("apply update at %s: %v", to, err)
	}
	_ = result
	m.delivered++
	m.checkNoLoops()
	if result.SelectedChanged {
		m.enqueueAllFrom(to)
	}
}

func (m *simMesh) checkNoLoops() {
	m.t.Helper()
	for _, start := range m.routers {
		route, ok := start.SelectedRoute(m.prefix)
		if !ok {
			continue
		}
		if !route.Neighbor.IsValid() {
			continue
		}
		if m.cost(start.Address, route.Neighbor) == Infinity {
			m.t.Fatalf("router %s selected dead link %s for %s", start.Address, route.Neighbor, m.prefix)
		}
		seen := map[netip.Addr]struct{}{start.Address: {}}
		current := route.Neighbor
		for {
			if _, ok := seen[current]; ok {
				m.t.Fatalf("forwarding loop involving %s for %s", current, m.prefix)
			}
			seen[current] = struct{}{}
			nextRouter := m.routers[current]
			if nextRouter == nil {
				m.t.Fatalf("next hop %s is not a router", current)
			}
			next, ok := nextRouter.SelectedRoute(m.prefix)
			if !ok {
				break
			}
			if !next.Neighbor.IsValid() {
				break
			}
			if m.cost(current, next.Neighbor) == Infinity {
				m.t.Fatalf("router %s selected dead link %s for %s", current, next.Neighbor, m.prefix)
			}
			current = next.Neighbor
		}
	}
}

func (m *simMesh) assertSelected(addr, next string) {
	m.t.Helper()
	a := m.addr(addr)
	r := m.routers[a]
	route, ok := r.SelectedRoute(m.prefix)
	if !ok {
		m.t.Fatalf("%s has no selected route for %s", addr, m.prefix)
	}
	if route.Neighbor != m.addr(next) {
		m.t.Fatalf("%s selects %s, want %s (route %+v)", addr, route.Neighbor, next, route)
	}
}

func (m *simMesh) routeString(addr string) string {
	r := m.routers[m.addr(addr)]
	route, ok := r.SelectedRoute(m.prefix)
	if !ok {
		return "<none>"
	}
	return fmt.Sprintf("via %s cost=%d metric=%d seq=%d", route.Neighbor, route.Cost, route.Metric, route.SeqNo)
}
