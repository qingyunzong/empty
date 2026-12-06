package babel

import (
	"fmt"
	"net/netip"
	"sort"
	"time"
)

// SourceKey identifies a Babel source: the advertised prefix and the
// originating router-id.
type SourceKey struct {
	Prefix   netip.Prefix
	RouterID RouterID
}

// Source is one entry in the Source Table.  Feasibility is the historical
// minimum distance ever accepted for this source.
type Source struct {
	Prefix      netip.Prefix
	RouterID    RouterID
	Feasibility Distance
	UpdatedAt   time.Time
}

// SourceTable records the strict feasibility distance per source.  It is safe
// for ordinary single-goroutine router use; concurrent users should guard it.
type SourceTable struct {
	Items map[SourceKey]*Source
}

// NewSourceTable creates an empty source table.
func NewSourceTable() *SourceTable {
	return &SourceTable{Items: make(map[SourceKey]*Source)}
}

// Get returns the source entry for key.
func (t *SourceTable) Get(prefix netip.Prefix, id RouterID) *Source {
	if t == nil {
		return nil
	}
	return t.Items[SourceKey{Prefix: prefix, RouterID: id}]
}

// Feasibility returns the feasibility distance for the source, if present.
func (t *SourceTable) Feasibility(prefix netip.Prefix, id RouterID) (Distance, bool) {
	s := t.Get(prefix, id)
	if s == nil {
		return Distance{}, false
	}
	return s.Feasibility, true
}

// Accept applies the RFC 8966 strict feasibility condition and, when the
// advertisement is feasible, advances the stored feasibility distance.
//
// A finite update is feasible when seqno > fs, or when seqno == fs and metric
// < fd.  A retraction (metric == Infinity) is accepted for route-table
// bookkeeping but never changes the source table.
func (t *SourceTable) Accept(prefix netip.Prefix, id RouterID, seq SeqNo, metric uint16, now time.Time) (bool, *Source) {
	if t.Items == nil {
		t.Items = make(map[SourceKey]*Source)
	}
	key := SourceKey{Prefix: prefix, RouterID: id}
	s := t.Items[key]
	if s == nil {
		if metric == Infinity {
			return false, nil
		}
		s = &Source{
			Prefix:      prefix,
			RouterID:    id,
			Feasibility: Distance{SeqNo: seq, Metric: metric},
			UpdatedAt:   now,
		}
		t.Items[key] = s
		return true, s
	}
	advertised := Distance{SeqNo: seq, Metric: metric}
	if !s.Feasibility.Feasible(advertised) {
		return false, s
	}
	if advertised.Metric == Infinity {
		return true, s
	}
	s.Feasibility = advertised
	s.UpdatedAt = now
	return true, s
}

// IsRouteFeasible reports whether a route's own advertised distance is still
// selectable with respect to the current source-table feasibility distance.
// The distance exactly equal to FD is the route that established FD and is
// selectable; older sequence numbers and larger metrics at the same seqno are
// not.
func (t *SourceTable) IsRouteFeasible(prefix netip.Prefix, id RouterID, seq SeqNo, metric uint16) bool {
	if metric == Infinity {
		return false
	}
	s := t.Get(prefix, id)
	if s == nil {
		return false
	}
	fd := s.Feasibility
	if SeqNoGreater(seq, fd.SeqNo) {
		return true
	}
	if SeqNoLess(seq, fd.SeqNo) {
		return false
	}
	return metric <= fd.Metric
}

// List returns all sources in deterministic prefix/router-id order.
func (t *SourceTable) List() []*Source {
	items := make([]*Source, 0, len(t.Items))
	for _, s := range t.Items {
		items = append(items, s)
	}
	sort.Slice(items, func(i, j int) bool {
		if c := items[i].Prefix.String(); c != items[j].Prefix.String() {
			return c < items[j].Prefix.String()
		}
		return items[i].RouterID.String() < items[j].RouterID.String()
	})
	return items
}

// ValidateSource checks a source key for obvious encoding errors.
func ValidateSource(prefix netip.Prefix, id RouterID) error {
	if !prefix.IsValid() {
		return fmt.Errorf("babel: invalid source prefix")
	}
	return nil
}
