package segmentdir

// Snapshot is an immutable view of the active segment set at a point in time.
// Every observed segment is pinned by a reference count for the lifetime of
// the snapshot, so reclamation can never remove a segment while any snapshot
// references it. Snapshot methods are safe for concurrent use, but a Snapshot
// must eventually be Released.
type Snapshot struct {
	d        *Directory
	segments []Segment
	entries  []*segEntry
	closed   bool
}

// Snapshot returns a consistent view of all currently active segments, ordered
// by MinKey. The returned Snapshot must be released exactly once via Release.
func (d *Directory) Snapshot() (*Snapshot, error) {
	d.mu.RLock()
	if d.closed {
		d.mu.RUnlock()
		return nil, ErrClosed
	}
	snap := &Snapshot{
		d:        d,
		segments: make([]Segment, len(d.active)),
		entries:  make([]*segEntry, len(d.active)),
	}
	// Pin while holding the read lock. A concurrent commit can only mark a
	// segment obsolete after removing it from d.active, which itself requires
	// d.mu.Lock and therefore cannot race this pin.
	for i, id := range d.active {
		e := d.entries[id]
		// Only active segments are reachable here. A commit that obsoletes a
		// segment needs d.mu.Lock, which cannot run while this read lock is
		// held, so every pinned entry is guaranteed active during the pin.
		e.refs.Add(1)
		snap.entries[i] = e
		// seg is immutable for the entry's lifetime, so a struct copy shares
		// the key slices safely; no per-segment allocation needed.
		snap.segments[i] = e.seg
	}
	d.mu.RUnlock()
	return snap, nil
}

// Segments returns the active segments at snapshot creation time, ordered by
// MinKey. The returned slice must not be modified.
func (s *Snapshot) Segments() []Segment {
	return s.segments
}

// Get returns the segment with the given id and true if it was active when the
// snapshot was taken.
func (s *Snapshot) Get(id uint64) (Segment, bool) {
	for i := range s.entries {
		if s.entries[i].seg.ID == id {
			return s.segments[i], true
		}
	}
	return Segment{}, false
}

// Release unpins every segment referenced by the snapshot. Segments that are
// obsolete and become unreferenced are scheduled for reclamation. Release is
// idempotent.
func (s *Snapshot) Release() {
	if s == nil || s.closed {
		return
	}
	s.closed = true
	d := s.d
	for _, e := range s.entries {
		remaining := e.refs.Add(-1)
		obsolete := e.state.Load() == uint32(stateObsolete)
		if remaining == 0 && obsolete {
			d.enqueueReclaim(e.seg.ID)
		}
	}
	s.segments = s.segments[:0]
	s.entries = s.entries[:0]
	s.entries = nil
	s.segments = nil
	s.d = nil
}
