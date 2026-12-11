package progress

import (
	"sort"
)

// Range is a half-open key interval [Start, End).
//
// Two intervals are adjacent when one ends exactly where the other begins;
// adjacent intervals are represented as one merged Range.
type Range struct {
	Start int64
	End   int64
}

// Valid reports whether the interval contains at least one key.
func (r Range) Valid() bool { return r.Start < r.End }

// Length returns the number of integer keys in the half-open interval.
func (r Range) Length() int64 {
	if !r.Valid() {
		return 0
	}
	return r.End - r.Start
}

// Contains reports whether key belongs to [Start, End).
func (r Range) Contains(key int64) bool {
	return r.Start <= key && key < r.End
}

// Overlaps reports whether r and other share at least one key.
// Adjacent half-open intervals do not overlap.
func (r Range) Overlaps(other Range) bool {
	return r.Start < other.End && other.Start < r.End
}

// Adjacent reports whether r and other can be joined without a key gap.
func (r Range) Adjacent(other Range) bool {
	return r.End == other.Start || other.End == r.Start
}

// Merge returns the smallest half-open interval containing both ranges.
func (r Range) Merge(other Range) Range {
	if r.Start > other.Start {
		r.Start = other.Start
	}
	if r.End < other.End {
		r.End = other.End
	}
	return r
}

// NormalizeRanges returns the sorted union of ranges. Invalid ranges are
// discarded. Overlapping and adjacent ranges are merged. The input slice is
// not modified.
func NormalizeRanges(input []Range) []Range {
	if len(input) == 0 {
		return nil
	}

	ranges := make([]Range, 0, len(input))
	for _, r := range input {
		if r.Valid() {
			ranges = append(ranges, r)
		}
	}
	if len(ranges) == 0 {
		return nil
	}

	sort.Slice(ranges, func(i, j int) bool {
		if ranges[i].Start != ranges[j].Start {
			return ranges[i].Start < ranges[j].Start
		}
		return ranges[i].End < ranges[j].End
	})

	merged := ranges[:0]
	for _, r := range ranges {
		if len(merged) == 0 || merged[len(merged)-1].End < r.Start {
			merged = append(merged, r)
			continue
		}
		if r.End > merged[len(merged)-1].End {
			merged[len(merged)-1].End = r.End
		}
	}
	return merged
}

// insertMerged inserts r into sorted disjoint ranges and merges every
// overlapping or adjacent interval. The returned slice is always normalized.
func insertMerged(ranges []Range, r Range) []Range {
	// First interval whose End can reach r.Start. Equality means adjacency.
	pos := sort.Search(len(ranges), func(i int) bool {
		return ranges[i].End >= r.Start
	})

	lo, hi := r.Start, r.End
	end := pos
	for end < len(ranges) && ranges[end].Start <= hi {
		if ranges[end].Start < lo {
			lo = ranges[end].Start
		}
		if ranges[end].End > hi {
			hi = ranges[end].End
		}
		end++
	}

	merged := Range{Start: lo, End: hi}
	if pos == end {
		// No existing interval touches r. Insert at pos.
		ranges = append(ranges, Range{})
		copy(ranges[pos+1:], ranges[pos:])
		ranges[pos] = merged
		return ranges
	}

	ranges[pos] = merged
	if end > pos+1 {
		copy(ranges[pos+1:], ranges[end:])
		ranges = ranges[:len(ranges)-(end-pos-1)]
	}
	return ranges
}

// totalLength sums the lengths of normalized disjoint ranges.
func totalLength(ranges []Range) int64 {
	var total int64
	for _, r := range ranges {
		total += r.Length()
	}
	return total
}
