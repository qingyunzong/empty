package mvccwatermark

import "sync/atomic"

const (
	segmentShift = 6
	segmentSize  = 1 << segmentShift
	segmentMask  = segmentSize - 1
)

type slotState uint32

const (
	slotUnused slotState = iota
	slotCommit
	slotActive
	slotReleased
)

// leaseSlot is one dense sequence coordinate. The state is the only mutable
// field and all transitions are atomic CAS or stores.
type leaseSlot struct {
	state atomic.Uint32
}

type segment struct {
	base  Seq
	slots [segmentSize]leaseSlot
}

type directory struct {
	segments []*segment
}

// Snapshot is an active read view lease. The caller must release it when the
// view is closed. Release is idempotent and safe to call concurrently.
type Snapshot struct {
	registry *Registry
	seq      Seq
	slot     *leaseSlot
}

// Seq returns the snapshot's visible sequence coordinate.
func (s *Snapshot) Seq() Seq {
	return s.seq
}

// Release closes the snapshot and makes its sequence eligible for watermark
// advancement.
func (s *Snapshot) Release() {
	if s.slot.state.CompareAndSwap(uint32(slotActive), uint32(slotReleased)) {
		s.registry.activeSnapshots.Add(-1)
		s.registry.advanceHead()
	}
}

// Released reports whether the lease has been closed.
func (s *Snapshot) Released() bool {
	return slotState(s.slot.state.Load()) == slotReleased
}

// Registry is a lock-free, segmented watermark registry.
//
// Every sequence allocated through the registry has a dense slot. Commit
// coordinates are terminal skip markers; snapshot coordinates move from active
// to released. The head cursor advances only over terminal slots. If it reaches
// an allocated but not yet published slot, Watermark conservatively returns that
// sequence rather than skipping the in-flight registration.
type Registry struct {
	nextSeq         atomic.Uint64
	directory       atomic.Pointer[directory]
	head            atomic.Uint64
	activeSnapshots atomic.Int64
}

// NewRegistry creates an empty registry with sequence one as its first coordinate.
func NewRegistry() *Registry {
	first := newSegment(0)
	directoryValue := &directory{segments: []*segment{first}}
	registry := &Registry{}
	registry.directory.Store(directoryValue)
	registry.head.Store(uint64(InvalidSeq) + 1)
	return registry
}

func newSegment(id int) *segment {
	return &segment{base: Seq(uint64(id)*segmentSize + 1)}
}

// LastSeq returns the highest sequence allocated so far.
func (r *Registry) LastSeq() Seq {
	return Seq(r.nextSeq.Load())
}

// ActiveCount returns the number of currently unreleased snapshots.
func (r *Registry) ActiveCount() int64 {
	return r.activeSnapshots.Load()
}

// AllocateSeq reserves the next monotonic sequence coordinate without marking it
// as a commit or snapshot. Callers should normally use Begin or CommitSeq so the
// slot publication is immediate.
func (r *Registry) AllocateSeq() Seq {
	return Seq(r.nextSeq.Add(1))
}

// CommitSeq allocates a sequence used by a committed write. Commit coordinates
// do not protect historical versions and are skipped by the watermark scan.
func (r *Registry) CommitSeq() Seq {
	seq := r.AllocateSeq()
	slot := r.slotFor(seq)
	slot.state.Store(uint32(slotCommit))
	return seq
}

// Begin allocates a snapshot sequence and registers an active read view.
// The returned lease is valid until Release.
func (r *Registry) Begin() *Snapshot {
	seq := r.AllocateSeq()
	return r.Register(seq)
}

// Register marks a registry-allocated sequence as an active snapshot. It is
// useful when a caller allocates the sequence through AllocateSeq and then
// establishes the read view.
func (r *Registry) Register(seq Seq) *Snapshot {
	if seq == InvalidSeq {
		panic("mvccwatermark: cannot register sequence zero")
	}
	slot := r.slotFor(seq)
	if !slot.state.CompareAndSwap(uint32(slotUnused), uint32(slotActive)) {
		panic("mvccwatermark: sequence is already registered or published")
	}
	r.activeSnapshots.Add(1)
	return &Snapshot{registry: r, seq: seq, slot: slot}
}

// Watermark returns a safe lower bound of all active snapshot sequences.
//
// The returned value may be one sequence below the exact oldest active snapshot
// while a registration is being published. It is never greater than the sequence
// needed by an active or in-flight snapshot. NoWatermark means the registry has
// no known active snapshot.
func (r *Registry) Watermark() Seq {
	return r.advanceHead()
}

func (r *Registry) advanceHead() Seq {
	for {
		head := Seq(r.head.Load())
		slot := r.slotFor(head)
		switch slotState(slot.state.Load()) {
		case slotActive:
			return head
		case slotReleased, slotCommit:
			if r.head.CompareAndSwap(uint64(head), uint64(head+1)) {
				continue
			}
		case slotUnused:
			if head <= r.LastSeq() {
				// The sequence has been reserved but its terminal/active state is
				// not published yet. Treat it as a conservative barrier.
				return head
			}
			return NoWatermark
		default:
			return NoWatermark
		}
	}
}

func (r *Registry) slotFor(seq Seq) *leaseSlot {
	zeroBased := uint64(seq) - 1
	segmentID := int(zeroBased >> segmentShift)
	offset := int(zeroBased & segmentMask)

	for {
		current := r.directory.Load()
		if segmentID < len(current.segments) {
			return &current.segments[segmentID].slots[offset]
		}

		extended := &directory{segments: make([]*segment, segmentID+1)}
		copy(extended.segments, current.segments)
		for id := len(current.segments); id <= segmentID; id++ {
			extended.segments[id] = newSegment(id)
		}
		if r.directory.CompareAndSwap(current, extended) {
			return &extended.segments[segmentID].slots[offset]
		}
	}
}
