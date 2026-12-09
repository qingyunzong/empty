package intervallock

import (
	"errors"
	"strings"
)

// ErrInvalidRange is returned when a lock interval cannot represent an ordered
// key range.
var ErrInvalidRange = errors.New("intervallock: invalid key range")

// Bound is one endpoint of a Range. Unbounded is valid only for a high bound.
type Bound struct {
	Key       string
	Inclusive bool
	Unbounded bool
}

// Range is a lexicographic interval over arbitrary byte strings represented
// by Go strings. The zero value is not meaningful; use the constructors.
type Range struct {
	Low  Bound
	High Bound
}

// FullRange covers every possible key.
func FullRange() Range {
	return Range{
		Low:  Bound{Key: "", Inclusive: true},
		High: Bound{Unbounded: true},
	}
}

// PointRange is the closed singleton interval containing exactly key.
func PointRange(key string) Range {
	bound := Bound{Key: key, Inclusive: true}
	return Range{Low: bound, High: bound}
}

// HalfOpenRange returns [start, end). An empty end string is an ordinary key;
// use FullRange or PrefixRange for an unbounded interval.
func HalfOpenRange(start, end string) Range {
	return Range{
		Low:  Bound{Key: start, Inclusive: true},
		High: Bound{Key: end, Inclusive: false},
	}
}

// ClosedRange returns [start, end].
func ClosedRange(start, end string) Range {
	return Range{
		Low:  Bound{Key: start, Inclusive: true},
		High: Bound{Key: end, Inclusive: true},
	}
}

// PrefixRange returns the lexicographic interval containing every key with
// the given prefix. Keys made entirely of 0xff bytes have no finite successor
// and therefore produce an unbounded high bound.
func PrefixRange(prefix string) Range {
	r := Range{Low: Bound{Key: prefix, Inclusive: true}}
	upper, ok := PrefixUpperBound(prefix)
	if !ok {
		r.High = Bound{Unbounded: true}
		return r
	}
	r.High = Bound{Key: upper, Inclusive: false}
	return r
}

// PrefixUpperBound returns the smallest exclusive boundary immediately after
// the prefix in lexicographic byte order.
func PrefixUpperBound(prefix string) (string, bool) {
	buf := []byte(prefix)
	for i := len(buf) - 1; i >= 0; i-- {
		if buf[i] < 0xff {
			buf[i]++
			return string(buf[:i+1]), true
		}
	}
	return "", false
}

// Valid reports whether the endpoints form a non-empty ordered interval.
func (r Range) Valid() bool {
	if r.Low.Unbounded {
		return false
	}
	if r.High.Unbounded {
		return true
	}
	if strings.Compare(r.Low.Key, r.High.Key) > 0 {
		return false
	}
	if r.Low.Key == r.High.Key && (!r.Low.Inclusive || !r.High.Inclusive) {
		return false
	}
	return true
}

// ContainsKey reports whether key belongs to the interval.
func (r Range) ContainsKey(key string) bool {
	if c := strings.Compare(key, r.Low.Key); c < 0 || (c == 0 && !r.Low.Inclusive) {
		return false
	}
	if r.High.Unbounded {
		return true
	}
	if c := strings.Compare(key, r.High.Key); c > 0 || (c == 0 && !r.High.Inclusive) {
		return false
	}
	return true
}

// Overlaps reports whether two intervals share any point in the logical key
// space. Adjacent half-open intervals do not overlap.
func (r Range) Overlaps(other Range) bool {
	return !upperBeforeLower(r.High, other.Low) && !upperBeforeLower(other.High, r.Low)
}

func upperBeforeLower(upper, lower Bound) bool {
	if upper.Unbounded {
		return false
	}
	switch strings.Compare(upper.Key, lower.Key) {
	case -1:
		return true
	case 1:
		return false
	default:
		return !upper.Inclusive || !lower.Inclusive
	}
}

func minLowBound(a, b Bound) Bound {
	if c := strings.Compare(a.Key, b.Key); c != 0 {
		if c < 0 {
			return a
		}
		return b
	}
	if a.Inclusive || !b.Inclusive {
		return a
	}
	return b
}

func maxHighBound(a, b Bound) Bound {
	if a.Unbounded {
		return a
	}
	if b.Unbounded {
		return b
	}
	if c := strings.Compare(a.Key, b.Key); c != 0 {
		if c > 0 {
			return a
		}
		return b
	}
	if a.Inclusive {
		return a
	}
	return b
}

// CompareRange gives a deterministic total ordering used by multi-lock
// acquisition helpers. It is not a conflict-order relation by itself.
func CompareRange(a, b Range) int {
	if c := compareStartBound(a.Low, b.Low); c != 0 {
		return c
	}
	return compareEndBound(a.High, b.High)
}

func compareStartBound(a, b Bound) int {
	if c := strings.Compare(a.Key, b.Key); c != 0 {
		return c
	}
	if a.Inclusive == b.Inclusive {
		return 0
	}
	if a.Inclusive {
		return -1
	}
	return 1
}

func compareEndBound(a, b Bound) int {
	if a.Unbounded != b.Unbounded {
		if a.Unbounded {
			return 1
		}
		return -1
	}
	if c := strings.Compare(a.Key, b.Key); c != 0 {
		return c
	}
	if a.Inclusive == b.Inclusive {
		return 0
	}
	if a.Inclusive {
		return 1
	}
	return -1
}

// Mode identifies the semantic strength of an interval lock.
type Mode uint8

const (
	// ModeShared is a range/gap read lock. Many shared ranges may overlap.
	ModeShared Mode = 1 << iota
	// ModeExclusive is a point or range write lock. It conflicts with every
	// other overlapping lock mode.
	ModeExclusive
	// ModeInsertIntent marks an intention to insert in a gap. It conflicts
	// with shared range scans and exclusive writers. Distinct insert intents
	// may coexist; callers needing same-key serialization use ModeExclusive.
	ModeInsertIntent
)

// Valid reports whether the mode is one of the supported lock modes.
func (m Mode) Valid() bool {
	switch m {
	case ModeShared, ModeExclusive, ModeInsertIntent:
		return true
	default:
		return false
	}
}

// ModesConflict implements the default interval lock compatibility matrix.
func ModesConflict(a, b Mode) bool {
	if a == ModeShared && b == ModeShared {
		return false
	}
	if a == ModeInsertIntent && b == ModeInsertIntent {
		return false
	}
	return true
}
