package ipvs

import "sort"

// wrrState holds per-VS smooth weighted-round-robin cursors.
type wrrState struct {
	currents map[RSKey]int64
}

// scheduler keeps per-VS scheduling state for the data plane.
type scheduler struct {
	states map[VSKey]*wrrState
}

func newScheduler() *scheduler {
	return &scheduler{states: map[VSKey]*wrrState{}}
}

// eligibleRS returns the backends of a VS that may receive new
// connections: weight > 0 and not terminating, in deterministic order.
func eligibleRS(t *Table, vs VSKey) []*RealServer {
	var out []*RealServer
	for _, rs := range t.RealServers {
		if rs.Key.VS == vs && rs.Weight > 0 && !rs.Terminating {
			out = append(out, rs)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Key.String() < out[j].Key.String() })
	return out
}

// pick selects one backend according to the VS scheduler.
func (s *scheduler) pick(vs *VirtualServer, cands []*RealServer) *RealServer {
	if vs.Scheduler == SchedulerLC {
		return pickLC(cands)
	}
	return s.pickSmoothWRR(vs.Key, cands)
}

// pickLC selects the backend with the fewest active connections;
// ties break deterministically by key order.
func pickLC(cands []*RealServer) *RealServer {
	best := cands[0]
	for _, c := range cands[1:] {
		if c.ActiveConns < best.ActiveConns {
			best = c
		}
	}
	return best
}

// pickSmoothWRR implements the nginx-style smooth weighted round
// robin, which also degrades to plain RR for equal weights.
func (s *scheduler) pickSmoothWRR(vs VSKey, cands []*RealServer) *RealServer {
	st, ok := s.states[vs]
	if !ok {
		st = &wrrState{currents: map[RSKey]int64{}}
		s.states[vs] = st
	}
	alive := make(map[RSKey]bool, len(cands))
	var best *RealServer
	var total int64
	for _, c := range cands {
		alive[c.Key] = true
		total += int64(c.Weight)
		st.currents[c.Key] += int64(c.Weight)
		if best == nil || st.currents[c.Key] > st.currents[best.Key] {
			best = c
		}
	}
	for k := range st.currents {
		if !alive[k] {
			delete(st.currents, k)
		}
	}
	st.currents[best.Key] -= total
	return best
}
