// Package vstore provides a persistent, crash-safe vector-clock store for
// multi-partition sync engines. It supports concurrent version advancement,
// causal snapshot merging, conflict detection and durable recovery.
package vstore

import (
	"fmt"
	"sort"
	"strings"
)

// Relation describes the causal relation between two vector clocks.
type Relation int

const (
	// Equal means both clocks are identical.
	Equal Relation = iota
	// Dominates means the receiver is strictly ahead of the other clock.
	Dominates
	// Dominated means the receiver is strictly behind the other clock.
	Dominated
	// Concurrent means neither clock dominates the other.
	Concurrent
)

func (r Relation) String() string {
	switch r {
	case Equal:
		return "equal"
	case Dominates:
		return "dominates"
	case Dominated:
		return "dominated"
	case Concurrent:
		return "concurrent"
	default:
		return "unknown"
	}
}

type clockPair struct {
	node string
	val  uint64
}

// Clock is a vector clock mapping node (partition) IDs to counters.
//
// Clock is a value type, but the underlying slice is shared by copies made
// with the = operator. Use Copy before mutating a Clock obtained from
// elsewhere. All Clock values returned by Store are independent copies.
type Clock struct {
	pairs []clockPair // sorted by node
}

// NewClock returns an empty vector clock.
func NewClock() Clock {
	return Clock{}
}

// ClockFromMap builds a Clock from a plain map, copying the entries and
// dropping zero counters.
func ClockFromMap(m map[string]uint64) Clock {
	c := NewClock()
	for k, val := range m {
		if val != 0 {
			c.pairs = append(c.pairs, clockPair{k, val})
		}
	}
	sort.Slice(c.pairs, func(i, j int) bool { return c.pairs[i].node < c.pairs[j].node })
	return c
}

// find returns the index of node, or where it would be inserted.
func (c Clock) find(node string) (int, bool) {
	i := sort.Search(len(c.pairs), func(i int) bool { return c.pairs[i].node >= node })
	if i < len(c.pairs) && c.pairs[i].node == node {
		return i, true
	}
	return i, false
}

// Get returns the counter for node, or 0 if absent.
func (c Clock) Get(node string) uint64 {
	if i, ok := c.find(node); ok {
		return c.pairs[i].val
	}
	return 0
}

// IsZero reports whether the clock has no positive counters.
func (c Clock) IsZero() bool {
	return len(c.pairs) == 0
}

// Nodes returns the sorted node IDs with positive counters.
func (c Clock) Nodes() []string {
	nodes := make([]string, len(c.pairs))
	for i, p := range c.pairs {
		nodes[i] = p.node
	}
	return nodes
}

// Copy returns an independent deep copy of the clock.
func (c Clock) Copy() Clock {
	out := make([]clockPair, len(c.pairs))
	copy(out, c.pairs)
	return Clock{pairs: out}
}

// Inc increments the counter for node and returns the new value.
func (c *Clock) Inc(node string) uint64 {
	i, ok := c.find(node)
	if ok {
		c.pairs[i].val++
		return c.pairs[i].val
	}
	c.pairs = append(c.pairs, clockPair{})
	copy(c.pairs[i+1:], c.pairs[i:])
	c.pairs[i] = clockPair{node, 1}
	return 1
}

// setMax sets the counter for node to val if val is larger.
func (c *Clock) setMax(node string, val uint64) {
	i, ok := c.find(node)
	if ok {
		if val > c.pairs[i].val {
			c.pairs[i].val = val
		}
		return
	}
	c.pairs = append(c.pairs, clockPair{})
	copy(c.pairs[i+1:], c.pairs[i:])
	c.pairs[i] = clockPair{node, val}
}

// Merge folds other into c by taking the component-wise maximum. It reports
// whether any component of c changed. Counters never decrease.
func (c *Clock) Merge(other Clock) bool {
	changed := false
	for _, p := range other.pairs {
		i, ok := c.find(p.node)
		if ok {
			if p.val > c.pairs[i].val {
				c.pairs[i].val = p.val
				changed = true
			}
		} else {
			c.pairs = append(c.pairs, clockPair{})
			copy(c.pairs[i+1:], c.pairs[i:])
			c.pairs[i] = p
			changed = true
		}
	}
	return changed
}

// Compare returns the causal relation of c to other.
func (c Clock) Compare(other Clock) Relation {
	less, greater := false, false
	i, j := 0, 0
	for i < len(c.pairs) || j < len(other.pairs) {
		var a, b uint64
		switch {
		case j >= len(other.pairs) || (i < len(c.pairs) && c.pairs[i].node < other.pairs[j].node):
			a, b = c.pairs[i].val, 0
			i++
		case i >= len(c.pairs) || other.pairs[j].node < c.pairs[i].node:
			a, b = 0, other.pairs[j].val
			j++
		default:
			a, b = c.pairs[i].val, other.pairs[j].val
			i++
			j++
		}
		if a < b {
			less = true
		} else if a > b {
			greater = true
		}
	}
	switch {
	case less && greater:
		return Concurrent
	case less:
		return Dominated
	case greater:
		return Dominates
	default:
		return Equal
	}
}

// String renders the clock deterministically as "a:1,b:2".
func (c Clock) String() string {
	var sb strings.Builder
	for i, p := range c.pairs {
		if i > 0 {
			sb.WriteByte(',')
		}
		fmt.Fprintf(&sb, "%s:%d", p.node, p.val)
	}
	return sb.String()
}
