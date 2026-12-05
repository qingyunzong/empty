// Package hotkey implements memory-bounded streaming heavy-hitter primitives
// using only the Go standard library:
//
//   - CountMinSketch with classic and Conservative Update (CU) modes, the
//     Count-Mean-Min denoised query and exact counter-wise merge;
//   - SpaceSaving, a deterministic bounded Top-K tracker backed by an O(1)
//     frequency-bucket doubly-linked Stream-Summary;
//   - SlidingWindow, a ring of W fixed-length sub-buckets that composes the
//     two structures and evicts the oldest sub-bucket on every rotation.
//
// All types are single-goroutine by design; shard or serialize access at the
// embedding layer if concurrent updates are required.
package hotkey

import (
	"errors"
	"hash/fnv"
	"sort"
)

// Mode selects the Count-Min update policy.
type Mode uint8

const (
	// ModeStandard is the classic Count-Min update: every row slot on the
	// key's hash path is incremented by the inserted weight.
	ModeStandard Mode = iota
	// ModeConservative is the Conservative Update policy. When inserting
	// weight c, only the path slots whose current counter is below
	// min_path + c are lifted to min_path + c; all other slots are left
	// untouched. The no-underestimate invariant Estimate(x) >= true(x) is
	// preserved while collision inflation is substantially reduced.
	ModeConservative
)

// ErrDimensionMismatch is returned by Merge when two sketches do not share
// the same depth and width (and therefore the same hash slot geometry).
var ErrDimensionMismatch = errors.New("hotkey: Count-Min sketches have different depth/width")

// CountMinSketch is a d-row by w-column Count-Min sketch. Every query returns
// the minimum of the d path counters, which is a sound upper bound on the
// true frequency under both update modes.
type CountMinSketch struct {
	depth   int
	width   int
	mode    Mode
	counts  [][]uint64
	rowSums []uint64
	total   uint64
}

// NewCountMinSketch creates a standard (non-conservative) sketch with d hash
// rows and w counters per row. d >= 1 and w >= 2 are required.
func NewCountMinSketch(depth, width int) *CountMinSketch {
	return NewCountMinWithMode(depth, width, ModeStandard)
}

// NewConservativeCountMinSketch creates a sketch using Conservative Update.
func NewConservativeCountMinSketch(depth, width int) *CountMinSketch {
	return NewCountMinWithMode(depth, width, ModeConservative)
}

// NewCountMinWithMode creates a sketch with the given update mode.
func NewCountMinWithMode(depth, width int, mode Mode) *CountMinSketch {
	if depth < 1 {
		panic("hotkey: Count-Min depth must be >= 1")
	}
	if width < 2 {
		panic("hotkey: Count-Min width must be >= 2")
	}
	s := &CountMinSketch{
		depth:   depth,
		width:   width,
		mode:    mode,
		counts:  make([][]uint64, depth),
		rowSums: make([]uint64, depth),
	}
	for i := range s.counts {
		s.counts[i] = make([]uint64, width)
	}
	return s
}

// Depth returns the number of hash rows d.
func (s *CountMinSketch) Depth() int { return s.depth }

// Width returns the number of counters per row w.
func (s *CountMinSketch) Width() int { return s.width }

// Mode returns the update mode.
func (s *CountMinSketch) Mode() Mode { return s.mode }

// Total returns the sum of all inserted weights (the stream mass N).
func (s *CountMinSketch) Total() uint64 { return s.total }

// MemoryBytes returns the approximate resident size of the counter storage in
// bytes. The footprint is fixed once d and w are chosen and never grows with
// the stream length.
func (s *CountMinSketch) MemoryBytes() int {
	return s.depth*s.width*8 + s.depth*8 + 64
}

// Reset zeroes all counters and the inserted-mass counter while keeping the
// geometry and update mode.
func (s *CountMinSketch) Reset() {
	for i := range s.counts {
		for j := range s.counts[i] {
			s.counts[i][j] = 0
		}
		s.rowSums[i] = 0
	}
	s.total = 0
}

// Clone returns a deep copy of the sketch.
func (s *CountMinSketch) Clone() *CountMinSketch {
	clone := &CountMinSketch{
		depth:   s.depth,
		width:   s.width,
		mode:    s.mode,
		total:   s.total,
		counts:  make([][]uint64, s.depth),
		rowSums: make([]uint64, s.depth),
	}
	for i := range s.counts {
		clone.counts[i] = append([]uint64(nil), s.counts[i]...)
		clone.rowSums[i] = s.rowSums[i]
	}
	return clone
}

// Merge adds every counter of other into s element-wise. Sketches produced by
// independent nodes/shards with identical geometry merge exactly: for the
// standard mode the merged array is identical to a sketch fed the union
// stream in any order, and for Conservative Update the merged counters still
// satisfy the no-underestimate invariant for the union stream. Row sums and
// total mass are merged as well. Modes may differ; the receiver's mode is
// used for subsequent updates.
func (s *CountMinSketch) Merge(other *CountMinSketch) error {
	if other == nil {
		return errors.New("hotkey: cannot merge a nil Count-Min sketch")
	}
	if s.depth != other.depth || s.width != other.width {
		return ErrDimensionMismatch
	}
	for i := range s.counts {
		dst := s.counts[i]
		src := other.counts[i]
		for j := range dst {
			dst[j] += src[j]
		}
		s.rowSums[i] += other.rowSums[i]
	}
	s.total += other.total
	return nil
}

// Update inserts one occurrence of key.
func (s *CountMinSketch) Update(key string) {
	s.UpdateN(key, 1)
}

// UpdateN inserts weight c for key. In Conservative mode the path slots below
// min_path + c are lifted to min_path + c exactly as specified; in standard
// mode every path slot is incremented by c.
func (s *CountMinSketch) UpdateN(key string, weight uint64) {
	if weight == 0 {
		return
	}
	h1, h2 := hashKey(key)
	s.total += weight

	if s.mode == ModeConservative {
		minPath := ^uint64(0)
		for row := 0; row < s.depth; row++ {
			idx := s.slot(row, h1, h2)
			if v := s.counts[row][idx]; v < minPath {
				minPath = v
			}
		}
		threshold := minPath + weight
		for row := 0; row < s.depth; row++ {
			idx := s.slot(row, h1, h2)
			cell := &s.counts[row][idx]
			if *cell < threshold {
				s.rowSums[row] += threshold - *cell
				*cell = threshold
			}
		}
		return
	}

	for row := 0; row < s.depth; row++ {
		idx := s.slot(row, h1, h2)
		s.counts[row][idx] += weight
		s.rowSums[row] += weight
	}
}

// Estimate returns the classic Count-Min point estimate, i.e. the minimum
// counter on the key's d hash path. It is a guaranteed upper bound:
// Estimate(key) >= trueFrequency(key) for every key and every update history
// under both modes, including after Merge.
func (s *CountMinSketch) Estimate(key string) uint64 {
	h1, h2 := hashKey(key)
	estimate := ^uint64(0)
	for row := 0; row < s.depth; row++ {
		idx := s.slot(row, h1, h2)
		if v := s.counts[row][idx]; v < estimate {
			estimate = v
		}
	}
	return estimate
}

// CountMeanMin returns the Count-Mean-Min denoised estimate (Deng and Rafiei,
// 2007). Each row residue subtracts the mean load of the other w-1 counters
// (the estimated collision noise); the median of the d residues is then
// capped by the sound Count-Min minimum because the median residue can
// over-estimate even more than the raw min. Unlike Estimate, this value is a
// bias-reduced floating-point approximation and may fall below the true
// frequency; it is intended for ranking and error-sensitive reporting.
func (s *CountMinSketch) CountMeanMin(key string) float64 {
	median := s.CountMeanMinMedian(key)
	if cm := float64(s.Estimate(key)); median > cm {
		return cm
	}
	return median
}

// CountMeanMinMedian returns the uncapped median of the de-noised row
// residues.
func (s *CountMinSketch) CountMeanMinMedian(key string) float64 {
	h1, h2 := hashKey(key)
	residues := make([]float64, s.depth)
	divisor := float64(s.width - 1)
	for row := 0; row < s.depth; row++ {
		idx := s.slot(row, h1, h2)
		counter := s.counts[row][idx]
		otherLoad := s.rowSums[row] - counter
		noise := float64(otherLoad) / divisor
		residues[row] = float64(counter) - noise
	}
	sort.Float64s(residues)
	if s.depth%2 == 1 {
		return residues[s.depth/2]
	}
	mid := s.depth / 2
	return (residues[mid-1] + residues[mid]) / 2
}

// slot maps a key's two base hashes to a column in the given row using
// double hashing with a per-row affine mixer. The hash family is fixed by the
// package, so every node using the same d and w computes identical slots.
func (s *CountMinSketch) slot(row int, h1, h2 uint64) int {
	mixed := h1 + uint64(row)*h2 + uint64(row+1)*0x9E3779B97F4A7C15
	return int(mixed % uint64(s.width))
}

// hashKey derives two independent 64-bit hashes with the standard library
// FNV family (FNV-1a and FNV-1).
func hashKey(key string) (uint64, uint64) {
	a := fnv.New64a()
	_, _ = a.Write([]byte(key))
	b := fnv.New64()
	_, _ = b.Write([]byte(key))
	return a.Sum64(), b.Sum64()
}
