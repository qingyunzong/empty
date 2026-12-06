package pfc

import (
	"errors"
	"fmt"
)

// ClassShare assigns a traffic class a percentage of the ETS bandwidth group.
type ClassShare struct {
	Class   int
	Percent uint32
}

// ETSConfig describes an IEEE 802.1Qaz hybrid ETS scheduler.
//
// StrictPriority is ordered from highest to lowest priority. Classes listed
// there are always selected before the bandwidth group when backlogged and
// not paused.
//
// BandwidthGroup is an optional weighted DRR group. Its percentages must sum
// to exactly 100. Every class in the group receives a quantum proportional to
// its percentage; with all member queues continuously backlogged, long-run
// transmitted-byte ratios converge to the configured percentages.
//
// QuantumUnitBytes is the number of bytes granted for each 1% of bandwidth in
// one DRR round. A zero value selects a default of 1000 bytes.
type ETSConfig struct {
	StrictPriority   []int
	BandwidthGroup   []ClassShare
	QuantumUnitBytes uint64
}

// QueueState describes one traffic class as seen by the scheduler.
type QueueState struct {
	Backlogged bool
	HeadBytes  int
	Paused     bool
}

// Selection is the class and head-packet size chosen for transmission.
type Selection struct {
	Class int
	Bytes int
}

type drrEntry struct {
	class   int
	percent uint32
	quantum int64
}

// ETS is a non-preemptive strict-priority plus bandwidth-group DRR scheduler.
// It is not safe for concurrent use.
type ETS struct {
	strict []int
	group  []drrEntry

	cursor  int
	deficit [PFCClassCount]int64
	fresh   [PFCClassCount]bool
}

// NewETS validates and constructs an ETS scheduler.
func NewETS(cfg ETSConfig) (*ETS, error) {
	seen := make(map[int]bool, PFCClassCount)
	for _, tc := range cfg.StrictPriority {
		if tc < 0 || tc >= PFCClassCount {
			return nil, fmt.Errorf("pfc: strict-priority class %d out of range", tc)
		}
		if seen[tc] {
			return nil, fmt.Errorf("pfc: class %d assigned twice", tc)
		}
		seen[tc] = true
	}

	var total uint32
	groupSeen := make(map[int]bool, len(cfg.BandwidthGroup))
	for _, share := range cfg.BandwidthGroup {
		if share.Class < 0 || share.Class >= PFCClassCount {
			return nil, fmt.Errorf("pfc: bandwidth-group class %d out of range", share.Class)
		}
		if groupSeen[share.Class] {
			return nil, fmt.Errorf("pfc: class %d appears twice in bandwidth group", share.Class)
		}
		if seen[share.Class] {
			return nil, fmt.Errorf("pfc: class %d is both strict and weighted", share.Class)
		}
		if share.Percent == 0 {
			return nil, fmt.Errorf("pfc: class %d has zero bandwidth share", share.Class)
		}
		if share.Percent > 100 {
			return nil, fmt.Errorf("pfc: class %d share %d%% exceeds 100%%", share.Class, share.Percent)
		}
		groupSeen[share.Class] = true
		seen[share.Class] = true
		if total > 100-share.Percent {
			return nil, errors.New("pfc: bandwidth group exceeds 100%")
		}
		total += share.Percent
	}
	if len(cfg.BandwidthGroup) > 0 && total != 100 {
		return nil, fmt.Errorf("pfc: bandwidth group percentages sum to %d%%, want 100%%", total)
	}
	if len(seen) == 0 {
		return nil, errors.New("pfc: ETS config has no traffic classes")
	}

	unit := cfg.QuantumUnitBytes
	if unit == 0 {
		unit = 1000
	}
	e := &ETS{
		strict: append([]int(nil), cfg.StrictPriority...),
	}
	for _, share := range cfg.BandwidthGroup {
		e.group = append(e.group, drrEntry{
			class:   share.Class,
			percent: share.Percent,
			quantum: int64(share.Percent) * int64(unit),
		})
	}
	for tc := 0; tc < PFCClassCount; tc++ {
		e.fresh[tc] = true
	}
	return e, nil
}

// StrictPriority returns the configured strict-priority class order.
func (e *ETS) StrictPriority() []int {
	return append([]int(nil), e.strict...)
}

// BandwidthGroup returns the configured weighted classes.
func (e *ETS) BandwidthGroup() []ClassShare {
	out := make([]ClassShare, len(e.group))
	for i, g := range e.group {
		out[i] = ClassShare{Class: g.class, Percent: g.percent}
	}
	return out
}

// Next selects the next class to transmit. A paused class is treated as
// temporarily ineligible without affecting the other traffic classes.
//
// The caller must actually dequeue exactly sel.Bytes bytes from sel.Class.
func (e *ETS) Next(states [PFCClassCount]QueueState) (Selection, bool) {
	for _, tc := range e.strict {
		st := states[tc]
		if st.Backlogged && !st.Paused && st.HeadBytes > 0 {
			return Selection{Class: tc, Bytes: st.HeadBytes}, true
		}
	}

	if len(e.group) == 0 {
		return Selection{}, false
	}

	// DRR gives each class one quantum per round. A round is complete after
	// every group member has been visited once. If no class has accumulated a
	// full packet yet, additional rounds are run until some class can send.
	// This guarantees progress even when the quantum is smaller than a packet.
	for {
		eligible := false
		limit := len(e.group)
		for i := 0; i < limit; i++ {
			idx := e.cursor
			entry := e.group[idx]
			st := states[entry.class]

			if !st.Backlogged || st.Paused || st.HeadBytes <= 0 {
				e.deficit[entry.class] = 0
				e.fresh[entry.class] = true
				e.advance()
				continue
			}
			eligible = true

			if e.fresh[entry.class] {
				e.deficit[entry.class] += entry.quantum
				e.fresh[entry.class] = false
			}
			if e.deficit[entry.class] >= int64(st.HeadBytes) {
				size := st.HeadBytes
				e.deficit[entry.class] -= int64(size)
				return Selection{Class: entry.class, Bytes: size}, true
			}
			e.fresh[entry.class] = true
			e.advance()
		}
		if !eligible {
			return Selection{}, false
		}
		// Every eligible class was visited and none had a full packet's
		// worth of deficit. Start another round with the cursor unchanged.
	}
}

func (e *ETS) advance() {
	e.cursor = (e.cursor + 1) % len(e.group)
}

// Reset clears all DRR deficits and returns the round-robin cursor to the
// first member of the bandwidth group.
func (e *ETS) Reset() {
	e.cursor = 0
	for tc := 0; tc < PFCClassCount; tc++ {
		e.deficit[tc] = 0
		e.fresh[tc] = true
	}
}
