package projector

import (
	"sort"
	"strings"
)

// VectorClock is a causal logical clock keyed by stream, producer, or partition
// coordinate. Missing coordinates are treated as zero.
type VectorClock map[string]uint64

// ClockRelation describes the causal relation between two vector clocks.
type ClockRelation int

const (
	ClockEqual ClockRelation = iota
	ClockBefore
	ClockAfter
	ClockConcurrent
)

// NewVectorClock creates an empty vector clock.
func NewVectorClock() VectorClock {
	return make(VectorClock)
}

// Clone returns an independent copy.
func (c VectorClock) Clone() VectorClock {
	clone := make(VectorClock, len(c))
	for key, value := range c {
		clone[key] = value
	}
	return clone
}

// Get returns the coordinate value or zero.
func (c VectorClock) Get(key string) uint64 {
	return c[key]
}

// Inc increments one coordinate.
func (c VectorClock) Inc(key string) uint64 {
	if c == nil {
		return 0
	}
	c[key]++
	return c[key]
}

// Merge takes the componentwise maximum with other.
func (c VectorClock) Merge(other VectorClock) {
	for key, value := range other {
		if value > c[key] {
			c[key] = value
		}
	}
}

// Compare returns the happens-before relation.
func CompareVectorClocks(a, b VectorClock) ClockRelation {
	aLeqB := true
	bLeqA := true
	for key, valueA := range a {
		valueB := b[key]
		if valueA > valueB {
			aLeqB = false
		}
		if valueB > valueA {
			bLeqA = false
		}
	}
	for key, valueB := range b {
		valueA := a[key]
		if valueA > valueB {
			aLeqB = false
		}
		if valueB > valueA {
			bLeqA = false
		}
	}

	switch {
	case aLeqB && bLeqA:
		return ClockEqual
	case aLeqB:
		return ClockBefore
	case bLeqA:
		return ClockAfter
	default:
		return ClockConcurrent
	}
}

// CanonicalString renders coordinates in sorted key order for deterministic
// logging, signing, or tie-breaking.
func (c VectorClock) CanonicalString() string {
	keys := make([]string, 0, len(c))
	for key := range c {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	parts := make([]string, 0, len(keys))
	for _, key := range keys {
		parts = append(parts, key+":"+uint64String(c[key]))
	}
	return strings.Join(parts, ",")
}

func uint64String(value uint64) string {
	if value == 0 {
		return "0"
	}
	var buffer [20]byte
	index := len(buffer)
	for value > 0 {
		index--
		buffer[index] = byte('0' + value%10)
		value /= 10
	}
	return string(buffer[index:])
}
