package segmentdir

import (
	"bytes"
	"errors"
	"sort"
)

// NewSegment is a segment to be atomically added by Commit. The directory
// assigns its id and creation time.
type NewSegment struct {
	File   string
	MinKey []byte
	MaxKey []byte
	Size   int64
}

func validateNew(n NewSegment) error {
	if n.File == "" || !isBaseName(n.File) {
		return errors.New("segmentdir: segment file must be a non-empty base name")
	}
	if bytes.Compare(n.MinKey, n.MaxKey) > 0 {
		return ErrInvalid
	}
	return nil
}

func isBaseName(name string) bool {
	for i := 0; i < len(name); i++ {
		if name[i] == '/' || name[i] == '\\' || name[i] == 0 {
			return false
		}
	}
	return name != "." && name != ".."
}

// overlaps reports whether two inclusive key ranges intersect.
func overlaps(a, b KeyRange) bool {
	return bytes.Compare(a.MinKey, b.MaxKey) <= 0 &&
		bytes.Compare(b.MinKey, a.MaxKey) <= 0
}

// Register atomically registers one immutable segment and makes it active.
// It returns the fully populated segment, including its assigned id.
//
// Register fails with ErrOverlap if the segment's key range intersects an
// already active segment. On success the registration is journaled before the
// call returns.
func (d *Directory) Register(n NewSegment) (Segment, error) {
	if err := validateNew(n); err != nil {
		return Segment{}, err
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.closed {
		return Segment{}, ErrClosed
	}

	seg := d.allocateLocked(n)
	if err := d.checkOverlapLocked([]Segment{seg}, nil); err != nil {
		return Segment{}, err
	}
	d.gen++
	if err := d.j.append(func() []byte {
		return encodeRegister(d.gen, seg)
	}, d.cfg.SyncAlways); err != nil {
		return Segment{}, err
	}
	d.applyRegisterLocked(seg)
	return seg.Clone(), nil
}

// Commit atomically applies a merge/replacement batch: every segment in added
// becomes active and every id in removedIDs stops being active, in one
// journaled state transition.
//
// The resulting active set is validated beforehand: all removed ids must be
// active, and no added range (nor pair of added ranges) may overlap any
// surviving or newly added active range. On failure nothing is journaled and
// the directory is untouched. On success the whole batch is durable as a
// single record, so a crash replays either the entire commit or none of it.
func (d *Directory) Commit(added []NewSegment, removedIDs []uint64) ([]Segment, error) {
	if len(added) == 0 && len(removedIDs) == 0 {
		return nil, ErrInvalid
	}
	for _, n := range added {
		if err := validateNew(n); err != nil {
			return nil, err
		}
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.closed {
		return nil, ErrClosed
	}

	removed := make(map[uint64]struct{}, len(removedIDs))
	for _, id := range removedIDs {
		e, ok := d.entries[id]
		if !ok || e.state.Load() != uint32(stateActive) {
			return nil, ErrNotFound
		}
		if _, dup := removed[id]; dup {
			return nil, ErrInvalid
		}
		removed[id] = struct{}{}
	}

	segs := make([]Segment, len(added))
	for i, n := range added {
		segs[i] = d.allocateLocked(n)
	}
	if err := d.checkOverlapLocked(segs, removed); err != nil {
		return nil, err
	}

	d.gen++
	if err := d.j.append(func() []byte {
		return encodeCommit(d.gen, segs, removedIDs)
	}, d.cfg.SyncAlways); err != nil {
		return nil, err
	}
	d.applyCommitLocked(segs, removedIDs)

	out := make([]Segment, len(segs))
	for i := range segs {
		out[i] = segs[i].Clone()
	}
	return out, nil
}

func (d *Directory) allocateLocked(n NewSegment) Segment {
	id := d.nextID
	d.nextID++
	return Segment{
		ID:        id,
		File:      n.File,
		MinKey:    append([]byte(nil), n.MinKey...),
		MaxKey:    append([]byte(nil), n.MaxKey...),
		Size:      n.Size,
		CreatedAt: d.now(),
	}
}

// checkOverlapLocked validates that inserting added after dropping removed
// leaves a pairwise-disjoint active key space. It builds the prospective
// ordered list and only inspects neighbor ranges, so cost is near-linear in
// the active set size.
func (d *Directory) checkOverlapLocked(added []Segment, removed map[uint64]struct{}) error {
	cur := make([]Segment, 0, len(d.active)+len(added))
	for _, id := range d.active {
		if _, drop := removed[id]; drop {
			continue
		}
		cur = append(cur, d.entries[id].seg)
	}
	for _, s := range added {
		idx := sort.Search(len(cur), func(i int) bool {
			return bytes.Compare(cur[i].MinKey, s.MinKey) >= 0
		})
		if idx > 0 && overlaps(cur[idx-1].rangeOf(), s.rangeOf()) {
			return ErrOverlap
		}
		if idx < len(cur) && overlaps(cur[idx].rangeOf(), s.rangeOf()) {
			return ErrOverlap
		}
		cur = append(cur, Segment{})
		copy(cur[idx+1:], cur[idx:])
		cur[idx] = s
	}
	return nil
}

func (d *Directory) applyRegisterLocked(seg Segment) {
	e := &segEntry{seg: seg}
	d.entries[seg.ID] = e
	idx := sort.Search(len(d.active), func(i int) bool {
		return bytes.Compare(d.entries[d.active[i]].seg.MinKey, seg.MinKey) >= 0
	})
	d.active = append(d.active, 0)
	copy(d.active[idx+1:], d.active[idx:])
	d.active[idx] = seg.ID
}

func (d *Directory) applyCommitLocked(added []Segment, removedIDs []uint64) {
	removed := make(map[uint64]struct{}, len(removedIDs))
	for _, id := range removedIDs {
		removed[id] = struct{}{}
		if e, ok := d.entries[id]; ok {
			e.state.Store(uint32(stateObsolete))
		}
	}

	kept := d.active[:0]
	for _, id := range d.active {
		if _, drop := removed[id]; !drop {
			kept = append(kept, id)
		}
	}
	d.active = kept

	for _, seg := range added {
		d.applyRegisterLocked(seg)
	}

	for id := range removed {
		e := d.entries[id]
		if e.refs.Load() == 0 {
			d.enqueueReclaim(id)
		}
	}
}
