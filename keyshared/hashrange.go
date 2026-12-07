// Package keyshared implements a Pulsar-style Key_Shared subscription
// dispatcher for streaming brokers: sticky hash-range routing over the
// 0..65535 hash space, an out-of-order individual-ack tracker with
// MarkDeletePosition advancement, and a RecentlyJoinedConsumers ordering
// barrier that protects per-key ordering across consumer scale up/down.
package keyshared

import (
	"fmt"
	"hash/fnv"
	"sort"
)

// HashSpaceSize is the number of hash slots: 0..65535.
const HashSpaceSize uint32 = 1 << 16

// HashRange is a closed interval [Start, End] over the hash space.
type HashRange struct {
	Start uint32
	End   uint32
}

// Contains reports whether h falls inside the range.
func (r HashRange) Contains(h uint32) bool { return h >= r.Start && h <= r.End }

// Len returns the number of hash slots covered by the range.
func (r HashRange) Len() uint64 { return uint64(r.End) - uint64(r.Start) + 1 }

func (r HashRange) String() string { return fmt.Sprintf("[%d, %d]", r.Start, r.End) }

// KeyHashOf maps an application key onto the 0..65535 hash space.
func KeyHashOf(key string) uint32 {
	h := fnv.New32a()
	_, _ = h.Write([]byte(key))
	return h.Sum32() & (HashSpaceSize - 1)
}

// StickyHashRangeRouter splits the 0..65535 hash space into non-overlapping
// closed ranges, one set per consumer, using a consistent-hashing ring.
// Adding or removing a consumer only migrates the ranges adjacent to that
// consumer's ring points, keeping key movement minimal.
type StickyHashRangeRouter struct {
	replicas   int
	points     map[uint32]string // ring point -> consumer id
	sorted     []uint32          // ring points, ascending
	byConsumer map[string][]uint32
}

// NewStickyHashRangeRouter creates a router where each consumer owns
// `replicas` points on the ring. More replicas give smoother range
// distribution. Values <= 0 default to 100.
func NewStickyHashRangeRouter(replicas int) *StickyHashRangeRouter {
	if replicas <= 0 {
		replicas = 100
	}
	return &StickyHashRangeRouter{
		replicas:   replicas,
		points:     make(map[uint32]string),
		byConsumer: make(map[string][]uint32),
	}
}

func hashPoint(id string, i int) uint32 {
	h := fnv.New32a()
	_, _ = h.Write([]byte(fmt.Sprintf("%s#%d", id, i)))
	return h.Sum32() & (HashSpaceSize - 1)
}

// AddConsumer places the consumer on the ring and returns the ranges now
// assigned to it. Re-adding an existing consumer is a no-op that returns
// its current ranges.
func (r *StickyHashRangeRouter) AddConsumer(id string) []HashRange {
	if _, ok := r.byConsumer[id]; ok {
		return r.RangesOf(id)
	}
	pts := make([]uint32, 0, r.replicas)
	for i := 0; i < r.replicas; i++ {
		p := hashPoint(id, i)
		for {
			if _, taken := r.points[p]; !taken {
				break
			}
			p = (p + 1) & (HashSpaceSize - 1)
		}
		r.points[p] = id
		pts = append(pts, p)
	}
	r.byConsumer[id] = pts
	r.rebuild()
	return r.RangesOf(id)
}

// RemoveConsumer takes the consumer off the ring. Its ranges are inherited
// by the owners of the neighbouring ring points.
func (r *StickyHashRangeRouter) RemoveConsumer(id string) {
	pts, ok := r.byConsumer[id]
	if !ok {
		return
	}
	for _, p := range pts {
		delete(r.points, p)
	}
	delete(r.byConsumer, id)
	r.rebuild()
}

func (r *StickyHashRangeRouter) rebuild() {
	r.sorted = r.sorted[:0]
	for p := range r.points {
		r.sorted = append(r.sorted, p)
	}
	sort.Slice(r.sorted, func(i, j int) bool { return r.sorted[i] < r.sorted[j] })
}

// Select returns the consumer owning the range that contains keyHash.
func (r *StickyHashRangeRouter) Select(keyHash uint32) (string, bool) {
	if len(r.sorted) == 0 {
		return "", false
	}
	kh := keyHash & (HashSpaceSize - 1)
	i := sort.Search(len(r.sorted), func(i int) bool { return r.sorted[i] >= kh })
	if i == len(r.sorted) {
		i = 0 // wrap around the ring
	}
	return r.points[r.sorted[i]], true
}

// Consumers returns the ids of all registered consumers.
func (r *StickyHashRangeRouter) Consumers() []string {
	out := make([]string, 0, len(r.byConsumer))
	for id := range r.byConsumer {
		out = append(out, id)
	}
	sort.Strings(out)
	return out
}

// Ranges returns, per consumer, the merged closed ranges tiling the whole
// hash space. The union of all ranges covers 0..65535 exactly once.
func (r *StickyHashRangeRouter) Ranges() map[string][]HashRange {
	out := make(map[string][]HashRange)
	n := len(r.sorted)
	if n == 0 {
		return out
	}
	for i, p := range r.sorted {
		owner := r.points[p]
		prev := r.sorted[(i-1+n)%n]
		if prev < p {
			out[owner] = append(out[owner], HashRange{Start: prev + 1, End: p})
			continue
		}
		// p is the smallest point: its range wraps past the end of the space.
		if prev+1 <= HashSpaceSize-1 {
			out[owner] = append(out[owner], HashRange{Start: prev + 1, End: HashSpaceSize - 1})
		}
		out[owner] = append(out[owner], HashRange{Start: 0, End: p})
	}
	for id, rs := range out {
		out[id] = mergeRanges(rs)
	}
	return out
}

// RangesOf returns the merged ranges owned by one consumer.
func (r *StickyHashRangeRouter) RangesOf(id string) []HashRange {
	return r.Ranges()[id]
}

func mergeRanges(rs []HashRange) []HashRange {
	if len(rs) == 0 {
		return rs
	}
	sort.Slice(rs, func(i, j int) bool { return rs[i].Start < rs[j].Start })
	out := []HashRange{rs[0]}
	for _, r := range rs[1:] {
		last := &out[len(out)-1]
		if r.Start <= last.End+1 {
			if r.End > last.End {
				last.End = r.End
			}
			continue
		}
		out = append(out, r)
	}
	return out
}
