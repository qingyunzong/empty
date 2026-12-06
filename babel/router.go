package babel

import (
	"fmt"
	"net/netip"
	"sort"
	"time"
)

// RouterConfig controls the local Babel control plane.
type RouterConfig struct {
	NeighborConfig        NeighborConfig
	RouteHoldFactor       float64
	SeqNoRequestHops      uint8
	DefaultUpdateInterval uint16
}

func (c RouterConfig) withDefaults() RouterConfig {
	if c.RouteHoldFactor <= 0 {
		c.RouteHoldFactor = 3.5
	}
	if c.SeqNoRequestHops == 0 {
		c.SeqNoRequestHops = 64
	}
	if c.DefaultUpdateInterval == 0 {
		c.DefaultUpdateInterval = 100
	}
	return c
}

// Starvation records that a prefix has no feasible route but has a known
// source whose sequence number can be requested.
type Starvation struct {
	Prefix       netip.Prefix
	RouterID     RouterID
	SeqNo        SeqNo
	LastNeighbor netip.Addr
}

// ApplyResult describes the local effect of one received Update.
type ApplyResult struct {
	Feasible        bool
	SelectedChanged bool
	Selected        *Route
	Starved         *Starvation
}

// Router is an in-memory Babel control-plane node.
type Router struct {
	Address netip.Addr
	ID      RouterID
	SeqNo   SeqNo
	Config  RouterConfig

	Neighbors *NeighborTable
	Sources   *SourceTable
	Routes    *RouteTable

	LocalPrefixes map[netip.Prefix]struct{}
	Selected      map[netip.Prefix]*Route
	LastSelected  map[netip.Prefix]*Route
	Starved       map[netip.Prefix]*Starvation
	Upstream      map[SourceKey]netip.Addr

	Cache   *SeqNoRequestCache
	Pending *PendingRequestTable
	Now     time.Time
}

// NewRouter creates a node with a stable address and router-id.
func NewRouter(addr netip.Addr, id RouterID, cfg RouterConfig) *Router {
	cfg = cfg.withDefaults()
	return &Router{
		Address:       addr,
		ID:            id,
		Config:        cfg,
		Neighbors:     NewNeighborTable(cfg.NeighborConfig),
		Sources:       NewSourceTable(),
		Routes:        NewRouteTable(),
		LocalPrefixes: make(map[netip.Prefix]struct{}),
		Selected:      make(map[netip.Prefix]*Route),
		LastSelected:  make(map[netip.Prefix]*Route),
		Starved:       make(map[netip.Prefix]*Starvation),
		Upstream:      make(map[SourceKey]netip.Addr),
		Cache:         NewSeqNoRequestCache(10*time.Second, 256),
		Pending:       NewPendingRequestTable(),
	}
}

// Originate adds a locally originated prefix.
func (r *Router) Originate(prefix netip.Prefix) {
	if !prefix.IsValid() {
		return
	}
	prefix = prefix.Masked()
	r.LocalPrefixes[prefix] = struct{}{}
	r.Selected[prefix] = &Route{
		Prefix:    prefix,
		Source:    r.ID,
		SeqNo:     r.SeqNo,
		Metric:    0,
		Cost:      0,
		UpdatedAt: r.Now,
	}
	delete(r.Starved, prefix)
}

// WithdrawLocal removes a locally originated prefix.
func (r *Router) WithdrawLocal(prefix netip.Prefix) {
	delete(r.LocalPrefixes, prefix.Masked())
	delete(r.Selected, prefix.Masked())
}

// IncrementSeqNo increases the node sequence number by exactly one modulo
// 2^16.  RFC 8966 requires no more than one increment per seqno request.
func (r *Router) IncrementSeqNo() SeqNo {
	r.SeqNo = SeqNoAdd(r.SeqNo, 1)
	for prefix := range r.LocalPrefixes {
		if route := r.Selected[prefix]; route != nil && !route.Neighbor.IsValid() {
			route.SeqNo = r.SeqNo
		}
	}
	return r.SeqNo
}

func addMetric(a, b uint16) uint16 {
	if a == Infinity || b == Infinity {
		return Infinity
	}
	sum := uint32(a) + uint32(b)
	if sum >= uint32(Infinity) {
		return Infinity
	}
	return uint16(sum)
}

// ApplyUpdate processes an Update received from neighbour from.
func (r *Router) ApplyUpdate(now time.Time, from netip.Addr, u Update) (ApplyResult, error) {
	r.Now = now
	if !u.Prefix.IsValid() {
		return ApplyResult{}, fmt.Errorf("babel: update has invalid prefix")
	}
	u.Prefix = u.Prefix.Masked()
	if err := validatePrefixAE(u.AE, u.Prefix); err != nil {
		return ApplyResult{}, err
	}
	if !u.HasRouterID {
		return ApplyResult{}, fmt.Errorf("babel: update has no router-id")
	}
	if u.Interval == 0 {
		return ApplyResult{}, fmt.Errorf("babel: update interval is zero")
	}
	n := r.Neighbors.Get(from)
	if n == nil {
		return ApplyResult{}, fmt.Errorf("babel: update from unknown neighbour %s", from)
	}
	linkCost := n.Cost(now)
	if !n.HasIHU {
		linkCost = Infinity
	}

	oldSelected := r.Selected[u.Prefix]
	prev := r.Routes.Get(u.Prefix, u.RouterID, from)
	if prev != nil && SeqNoLess(u.SeqNo, prev.SeqNo) {
		return ApplyResult{Feasible: false, Selected: oldSelected}, nil
	}

	feasible := false
	if u.Metric != Infinity {
		var src *Source
		var accepted bool
		accepted, src = r.Sources.Accept(u.Prefix, u.RouterID, u.SeqNo, u.Metric, now)
		feasible = accepted
		if feasible && src != nil {
			r.Upstream[SourceKey{Prefix: u.Prefix, RouterID: u.RouterID}] = from
			if pending := r.Pending.Get(u.Prefix, u.RouterID); pending != nil &&
				!SeqNoLess(u.SeqNo, pending.SeqNo) {
				r.Pending.Delete(u.Prefix, u.RouterID)
			}
		}
	}

	route := &Route{
		Prefix:    u.Prefix,
		Source:    u.RouterID,
		Neighbor:  from,
		SeqNo:     u.SeqNo,
		Metric:    u.Metric,
		Interval:  u.Interval,
		UpdatedAt: now,
	}
	if u.Metric == Infinity {
		route.Cost = Infinity
		route.Infinite = true
	} else {
		route.Cost = addMetric(linkCost, u.Metric)
	}
	if u.Interval != Infinity {
		holdFactor := r.Config.RouteHoldFactor
		route.ExpiresAt = now.Add(time.Duration(holdFactor * float64(CentisecondsToDuration(u.Interval))))
		route.HasExpiry = true
	}
	r.Routes.Put(route)
	r.recompute(u.Prefix, now)
	newSelected := r.Selected[u.Prefix]
	res := ApplyResult{
		Feasible:        feasible,
		SelectedChanged: selectedChanged(oldSelected, newSelected),
		Selected:        newSelected,
		Starved:         r.Starved[u.Prefix],
	}
	return res, nil
}

func selectedChanged(a, b *Route) bool {
	if a == nil && b == nil {
		return false
	}
	if a == nil || b == nil {
		return true
	}
	return a.Source != b.Source || a.Neighbor != b.Neighbor || a.SeqNo != b.SeqNo || a.Cost != b.Cost
}

// recompute selects the best feasible route for prefix.
func (r *Router) recompute(prefix netip.Prefix, now time.Time) {
	prefix = prefix.Masked()
	if _, local := r.LocalPrefixes[prefix]; local {
		r.Selected[prefix] = &Route{
			Prefix:    prefix,
			Source:    r.ID,
			SeqNo:     r.SeqNo,
			Metric:    0,
			Cost:      0,
			UpdatedAt: now,
		}
		delete(r.Starved, prefix)
		return
	}

	var best *Route
	for _, route := range r.Routes.ForPrefix(prefix) {
		if route.Infinite || route.Metric == Infinity {
			continue
		}
		n := r.Neighbors.Get(route.Neighbor)
		if n == nil {
			continue
		}
		linkCost := n.Cost(now)
		if linkCost == Infinity {
			continue
		}
		route.Cost = addMetric(linkCost, route.Metric)
		if route.Cost == Infinity {
			continue
		}
		if !r.Sources.IsRouteFeasible(prefix, route.Source, route.SeqNo, route.Metric) {
			continue
		}
		if best == nil || CompareRoutes(route, best) < 0 {
			best = route
		}
	}

	old := r.Selected[prefix]
	if old != nil && old.Neighbor.IsValid() {
		cp := *old
		r.LastSelected[prefix] = &cp
	}
	if best == nil {
		delete(r.Selected, prefix)
		r.markStarved(prefix, old)
		return
	}
	r.Selected[prefix] = best
	delete(r.Starved, prefix)
}

func (r *Router) markStarved(prefix netip.Prefix, old *Route) {
	var source RouterID
	var haveSource bool
	var lastNeighbor netip.Addr
	if last := r.LastSelected[prefix]; last != nil {
		source = last.Source
		lastNeighbor = last.Neighbor
		haveSource = true
	} else if old != nil {
		source = old.Source
		lastNeighbor = old.Neighbor
		haveSource = true
	}
	if !haveSource {
		var best *Source
		for _, route := range r.Routes.ForPrefix(prefix) {
			s := r.Sources.Get(prefix, route.Source)
			if s == nil {
				continue
			}
			if best == nil || SeqNoGreater(s.Feasibility.SeqNo, best.Feasibility.SeqNo) ||
				(s.Feasibility.SeqNo == best.Feasibility.SeqNo && s.UpdatedAt.After(best.UpdatedAt)) {
				best = s
			}
		}
		if best == nil {
			return
		}
		source = best.RouterID
		haveSource = true
	}
	src := r.Sources.Get(prefix, source)
	if src == nil {
		return
	}
	r.Starved[prefix] = &Starvation{
		Prefix:       prefix,
		RouterID:     source,
		SeqNo:        SeqNoAdd(src.Feasibility.SeqNo, 1),
		LastNeighbor: lastNeighbor,
	}
}

// RecomputeAll discards cached link costs and reruns selection for every
// known prefix.  It is called after a link-quality change or expiry.
func (r *Router) RecomputeAll(now time.Time) []netip.Prefix {
	r.Now = now
	prefixes := make(map[netip.Prefix]struct{})
	for _, route := range r.Routes.Items {
		prefixes[route.Prefix] = struct{}{}
	}
	for p := range r.LocalPrefixes {
		prefixes[p] = struct{}{}
	}
	out := make([]netip.Prefix, 0, len(prefixes))
	for p := range prefixes {
		r.recompute(p, now)
		out = append(out, p)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].String() < out[j].String() })
	return out
}

// Expire advances neighbour and route timers and recomputes affected routes.
func (r *Router) Expire(now time.Time) []netip.Prefix {
	r.Now = now
	r.Neighbors.Expire(now)
	expired := r.Routes.Expire(now)
	seen := make(map[netip.Prefix]struct{})
	for _, p := range expired {
		seen[p] = struct{}{}
	}
	for _, route := range r.Routes.Items {
		seen[route.Prefix] = struct{}{}
	}
	out := make([]netip.Prefix, 0, len(seen))
	for p := range seen {
		r.recompute(p, now)
		out = append(out, p)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].String() < out[j].String() })
	return out
}

// SelectedRoute returns a copy of the selected route for a prefix.
func (r *Router) SelectedRoute(prefix netip.Prefix) (Route, bool) {
	route := r.Selected[prefix.Masked()]
	if route == nil {
		return Route{}, false
	}
	return *route, true
}

// ForwardingNextHop returns the selected neighbour for a prefix.  The boolean
// is false for a local prefix or an unavailable route.
func (r *Router) ForwardingNextHop(prefix netip.Prefix) (netip.Addr, bool) {
	route, ok := r.SelectedRoute(prefix)
	if !ok {
		return netip.Addr{}, false
	}
	if !route.Neighbor.IsValid() {
		return netip.Addr{}, false
	}
	return route.Neighbor, true
}

// Advertisements builds the selected-route update set this node would send.
func (r *Router) Advertisements(now time.Time) []Update {
	type item struct {
		prefix netip.Prefix
		route  *Route
	}
	items := make([]item, 0, len(r.Selected))
	for p, route := range r.Selected {
		cp := *route
		items = append(items, item{prefix: p, route: &cp})
	}
	sort.Slice(items, func(i, j int) bool { return items[i].prefix.String() < items[j].prefix.String() })
	out := make([]Update, 0, len(items))
	for _, it := range items {
		interval := r.Config.DefaultUpdateInterval
		if _, local := r.LocalPrefixes[it.prefix]; local {
			out = append(out, Update{
				AE:          encodingForPrefix(it.prefix),
				Flags:       UpdatePrefixFlag,
				Prefix:      it.prefix,
				Interval:    interval,
				SeqNo:       r.SeqNo,
				Metric:      0,
				RouterID:    r.ID,
				HasRouterID: true,
			})
			continue
		}
		if it.route == nil || it.route.Metric == Infinity {
			continue
		}
		out = append(out, Update{
			AE:          encodingForPrefix(it.prefix),
			Flags:       UpdatePrefixFlag,
			Prefix:      it.prefix,
			Interval:    interval,
			SeqNo:       it.route.SeqNo,
			Metric:      it.route.Cost,
			RouterID:    it.route.Source,
			HasRouterID: true,
		})
	}
	return out
}

func encodingForPrefix(p netip.Prefix) AddressEncoding {
	if p.Addr().Is4() {
		return AEIPv4
	}
	return AEIPv6
}

// DrainStarvations creates seqno requests for prefixes that currently have no
// feasible route.  Requests are only emitted once per pending-request entry.
func (r *Router) DrainStarvations(now time.Time, from netip.Addr, upstream func(RouterID, netip.Prefix) (netip.Addr, bool)) []RequestAction {
	r.Now = now
	r.Cache.Clean(now)
	r.Pending.Clean(now)
	prefixes := make([]netip.Prefix, 0, len(r.Starved))
	for p := range r.Starved {
		prefixes = append(prefixes, p)
	}
	sort.Slice(prefixes, func(i, j int) bool { return prefixes[i].String() < prefixes[j].String() })
	actions := make([]RequestAction, 0, len(prefixes))
	for _, p := range prefixes {
		starved := r.Starved[p]
		if starved == nil {
			continue
		}
		key := SourceKey{Prefix: p, RouterID: starved.RouterID}
		if r.Pending.Contains(key) {
			continue
		}
		to, ok := r.reversePath(p, starved.RouterID, from)
		if !ok && upstream != nil {
			to, ok = upstream(starved.RouterID, p)
		}
		if !ok {
			to = starved.LastNeighbor
			ok = to.IsValid()
		}
		if !ok {
			continue
		}
		req := SeqNoRequest{
			AE:       encodingForPrefix(p),
			Prefix:   p,
			SeqNo:    starved.SeqNo,
			HopCount: r.Config.SeqNoRequestHops,
			RouterID: starved.RouterID,
		}
		if r.Cache.Redundant(now, req) {
			continue
		}
		r.Cache.Mark(now, req)
		r.Pending.Put(&PendingSeqNoRequest{
			Prefix:    p,
			RouterID:  starved.RouterID,
			SeqNo:     starved.SeqNo,
			Neighbor:  from,
			Target:    to,
			Attempts:  1,
			CreatedAt: now,
			ExpiresAt: now.Add(r.Cache.TTL),
		})
		actions = append(actions, RequestAction{
			Request: req,
			From:    from,
			To:      to,
		})
	}
	return actions
}

func (r *Router) reversePath(prefix netip.Prefix, id RouterID, avoid netip.Addr) (netip.Addr, bool) {
	var best *Route
	var bestCost uint16
	for _, route := range r.Routes.ForSource(prefix, id) {
		if route.Neighbor == avoid || !route.Neighbor.IsValid() {
			continue
		}
		n := r.Neighbors.Get(route.Neighbor)
		if n == nil {
			continue
		}
		cost := n.Cost(r.Now)
		if cost == Infinity {
			continue
		}
		if best == nil || cost < bestCost || (cost == bestCost && route.Neighbor.Compare(best.Neighbor) < 0) {
			cp := *route
			best = &cp
			bestCost = cost
		}
	}
	if best == nil {
		return netip.Addr{}, false
	}
	return best.Neighbor, true
}

// ApplyLinkCost permits tests or a dynamic link layer to force a neighbour's
// txcost, e.g. to model abrupt radio quality changes.
func (r *Router) ApplyLinkCost(now time.Time, addr netip.Addr, txcost uint16) {
	n := r.Neighbors.Touch(now, addr)
	n.TxCost = txcost
	n.HasIHU = true
	n.IHUDeadline = now.Add(365 * 24 * time.Hour)
}

// SelectedTable returns a snapshot of selected routes keyed by prefix.
func (r *Router) SelectedTable() map[netip.Prefix]Route {
	out := make(map[netip.Prefix]Route, len(r.Selected))
	for p, route := range r.Selected {
		out[p] = *route
	}
	return out
}

// CheckForwardingLoop walks the selected next-hop graph from start until it
// reaches prefix's origin/local router or finds a cycle/black hole.  The
// neighbours are supplied by addrToRouter.
func CheckForwardingLoop(start netip.Addr, prefix netip.Prefix, addrToRouter map[netip.Addr]*Router) error {
	current := start
	seen := make(map[netip.Addr]struct{})
	for {
		if _, ok := seen[current]; ok {
			return fmt.Errorf("babel: forwarding loop at %s for %s", current, prefix)
		}
		seen[current] = struct{}{}
		router := addrToRouter[current]
		if router == nil {
			return fmt.Errorf("babel: missing router %s", current)
		}
		route, ok := router.SelectedRoute(prefix)
		if !ok {
			return fmt.Errorf("babel: %s has no route for %s", current, prefix)
		}
		if !route.Neighbor.IsValid() {
			return nil
		}
		current = route.Neighbor
	}
}
