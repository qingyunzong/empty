package segreg

import (
	"os"
	"sort"
	"sync/atomic"
)

// retireEntry is one item in the deferred physical retirement queue.
type retireEntry struct {
	id  ID
	gen uint64 // generation at which the segment was retired
	seg *Segment
}

// ReapResult reports one pass of the deferred reaper.
type ReapResult struct {
	Reaped     int   // segments physically closed and unlinked
	Remaining  int   // entries still pinned by views or generations
	BytesFreed int64 // disk bytes returned by this pass
}

// CreateSegment allocates a new physical segment, publishes it in a fresh
// generation and persists the updated manifest.
func (r *Registry) CreateSegment() (*Segment, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.closed {
		return nil, ErrClosed
	}

	id := r.nextID + 1
	path := segmentPath(r.dir, id)
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR|os.O_EXCL, 0o644)
	if err != nil {
		return nil, err
	}
	gen := atomic.AddUint64(&r.generation, 1)
	seg := &Segment{
		id:    id,
		gen:   gen,
		path:  path,
		file:  f,
		state: stateActive,
	}
	r.segments[id] = seg
	r.nextID = id
	r.activeIDs = append(r.activeIDs, id)
	sort.Slice(r.activeIDs, func(i, j int) bool { return r.activeIDs[i] < r.activeIDs[j] })

	if err := r.writeManifestLocked(); err != nil {
		_ = f.Close()
		delete(r.segments, id)
		r.activeIDs = r.activeIDs[:len(r.activeIDs)-1]
		return nil, err
	}
	return seg, nil
}

// WriteAt writes into the physical segment and tracks its logical size.
func (s *Segment) WriteAt(p []byte, off int64) (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.state == stateClosed || s.file == nil {
		return 0, ErrSegmentRetired
	}
	n, err := s.file.WriteAt(p, off)
	if end := off + int64(n); end > s.size {
		s.size = end
	}
	return n, err
}

// Retire removes the given segments from the active table at a fresh
// generation and queues them for deferred physical reclamation. Retiring an
// already retired or unknown id is a no-op for that id. Readers holding views
// that captured the segments keep uninterrupted read access.
func (r *Registry) Retire(ids ...ID) error {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.closed {
		return ErrClosed
	}

	gen := atomic.AddUint64(&r.generation, 1)
	changed := false
	var queued []retireRecord

	for _, id := range ids {
		seg, ok := r.segments[id]
		if !ok {
			continue
		}
		seg.mu.Lock()
		if seg.state != stateActive {
			seg.mu.Unlock()
			continue
		}
		seg.state = stateRetired
		seg.retireGen = gen
		seg.mu.Unlock()

		r.removeActiveLocked(id)
		r.retired = append(r.retired, &retireEntry{id: id, gen: gen, seg: seg})
		queued = append(queued, retireRecord{ID: id, Generation: gen})
		changed = true
	}
	if !changed {
		return nil
	}

	if err := r.appendJournalLocked(queued); err != nil {
		return err
	}
	if err := r.writeManifestLocked(); err != nil {
		return err
	}
	r.kickReaper()
	return nil
}

// InstallMerge is the typical merge helper: it retires every old segment in
// oldIDs after replacement has been created and published. Both operations
// advance the generation, so views acquired before the merge keep pinning the
// old segments while new views only see the replacement.
func (r *Registry) InstallMerge(oldIDs ...ID) error {
	return r.Retire(oldIDs...)
}

func (r *Registry) removeActiveLocked(id ID) {
	idx := sort.Search(len(r.activeIDs), func(i int) bool { return r.activeIDs[i] >= id })
	if idx < len(r.activeIDs) && r.activeIDs[idx] == id {
		r.activeIDs = append(r.activeIDs[:idx], r.activeIDs[idx+1:]...)
	}
}

// Reap runs one reclamation pass over the retirement queue. A queued segment
// is physically closed and unlinked only when both hold:
//
//   - no view references it (reference count drained to zero), and
//   - its retirement generation is below the low-water mark of live view
//     generations, i.e. no current or future view can observe it.
//
// Entries still pinned are retained in order, guaranteeing that in-flight
// reads never encounter a closed descriptor.
func (r *Registry) Reap() (ReapResult, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.reapLocked()
}

func (r *Registry) reap() ReapResult {
	r.mu.Lock()
	defer r.mu.Unlock()
	res, err := r.reapLocked()
	if err != nil {
		return res
	}
	return res
}

func (r *Registry) reapLocked() (ReapResult, error) {
	minView := r.minViewGenLocked()
	remaining := make([]*retireEntry, 0, len(r.retired))
	var result ReapResult
	var reapedIDs []ID

	for _, entry := range r.retired {
		refs := entry.seg.RefCount()
		eligible := refs == 0 && (minView == 0 || entry.gen < minView)
		if !eligible {
			remaining = append(remaining, entry)
			continue
		}

		size := entry.seg.Size()
		if err := entry.seg.closeLocked(); err != nil {
			r.retired = remaining
			return result, err
		}
		if err := os.Remove(entry.seg.path); err != nil && !os.IsNotExist(err) {
			r.retired = remaining
			return result, err
		}
		delete(r.segments, entry.id)
		reapedIDs = append(reapedIDs, entry.id)
		result.Reaped++
		result.BytesFreed += size
	}
	r.retired = remaining
	result.Remaining = len(remaining)

	if len(reapedIDs) > 0 || len(remaining) == 0 {
		if err := r.rewriteJournalLocked(); err != nil {
			return result, err
		}
	}
	if len(reapedIDs) > 0 {
		atomic.AddInt64(&r.stats.reaped, int64(result.Reaped))
		atomic.AddInt64(&r.stats.bytes, result.BytesFreed)
	}
	return result, nil
}

// RetireQueueLen returns the number of segments awaiting physical reclamation.
func (r *Registry) RetireQueueLen() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	return len(r.retired)
}
