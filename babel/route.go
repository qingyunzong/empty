package babel

import (
	"net/netip"
	"sort"
	"time"
)

// RouteKey identifies a route advertised by one neighbour for one source.
type RouteKey struct {
	Prefix   netip.Prefix
	Source   RouterID
	Neighbor netip.Addr
}

// Route is an entry in the route table.  Metric is the advertised metric from
// the neighbour; Cost includes the current local link cost.
type Route struct {
	Prefix    netip.Prefix
	Source    RouterID
	Neighbor  netip.Addr
	SeqNo     SeqNo
	Metric    uint16
	Cost      uint16
	Interval  uint16
	UpdatedAt time.Time
	ExpiresAt time.Time
	HasExpiry bool
	Infinite  bool
}

// RouteTable stores all route advertisements, including currently unfeasible
// ones (which are useful for forwarding seqno requests toward a source).
type RouteTable struct {
	Items map[RouteKey]*Route
}

// NewRouteTable creates an empty route table.
func NewRouteTable() *RouteTable {
	return &RouteTable{Items: make(map[RouteKey]*Route)}
}

// Put inserts or replaces a route entry.
func (t *RouteTable) Put(r *Route) {
	if t.Items == nil {
		t.Items = make(map[RouteKey]*Route)
	}
	t.Items[RouteKey{Prefix: r.Prefix, Source: r.Source, Neighbor: r.Neighbor}] = r
}

// Remove deletes an entry.
func (t *RouteTable) Remove(prefix netip.Prefix, source RouterID, neighbor netip.Addr) {
	delete(t.Items, RouteKey{Prefix: prefix, Source: source, Neighbor: neighbor})
}

// Get returns one route entry.
func (t *RouteTable) Get(prefix netip.Prefix, source RouterID, neighbor netip.Addr) *Route {
	if t == nil {
		return nil
	}
	return t.Items[RouteKey{Prefix: prefix, Source: source, Neighbor: neighbor}]
}

// ForPrefix returns routes for a prefix in deterministic order.
func (t *RouteTable) ForPrefix(prefix netip.Prefix) []*Route {
	out := make([]*Route, 0)
	for _, r := range t.Items {
		if r.Prefix == prefix {
			out = append(out, r)
		}
	}
	sortRoutes(out)
	return out
}

// ForNeighbor returns all routes learned from a neighbour.
func (t *RouteTable) ForNeighbor(addr netip.Addr) []*Route {
	out := make([]*Route, 0)
	for _, r := range t.Items {
		if r.Neighbor == addr {
			out = append(out, r)
		}
	}
	sortRoutes(out)
	return out
}

// ForSource returns routes for (prefix, source) in deterministic order.
func (t *RouteTable) ForSource(prefix netip.Prefix, source RouterID) []*Route {
	out := make([]*Route, 0)
	for _, r := range t.Items {
		if r.Prefix == prefix && r.Source == source {
			out = append(out, r)
		}
	}
	sortRoutes(out)
	return out
}

// Expire retracts routes whose hold times have elapsed.  It returns the
// affected prefixes.
func (t *RouteTable) Expire(now time.Time) []netip.Prefix {
	prefixes := make(map[netip.Prefix]struct{})
	for _, r := range t.Items {
		if r.HasExpiry && !r.Infinite && !now.Before(r.ExpiresAt) {
			r.Metric = Infinity
			r.Cost = Infinity
			r.Infinite = true
			prefixes[r.Prefix] = struct{}{}
		}
	}
	out := make([]netip.Prefix, 0, len(prefixes))
	for p := range prefixes {
		out = append(out, p)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].String() < out[j].String() })
	return out
}

// CompareRoutes provides deterministic ordering: cost, source, neighbour.
func CompareRoutes(a, b *Route) int {
	if a.Cost != b.Cost {
		if a.Cost < b.Cost {
			return -1
		}
		return 1
	}
	if a.Source != b.Source {
		if a.Source.String() < b.Source.String() {
			return -1
		}
		return 1
	}
	if a.Neighbor.Compare(b.Neighbor) < 0 {
		return -1
	}
	if a.Neighbor.Compare(b.Neighbor) > 0 {
		return 1
	}
	return 0
}

func sortRoutes(routes []*Route) {
	sort.Slice(routes, func(i, j int) bool { return CompareRoutes(routes[i], routes[j]) < 0 })
}
