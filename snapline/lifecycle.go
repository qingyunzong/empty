package snapline

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync/atomic"
	"time"
)

// NewSegment allocates a new segment ID and creates its backing file
// atomically, then registers it with the graph and pins it.
//
// The pin keeps the segment protected even though no snapshot references it
// yet, so a background GC pass cannot reclaim an in-flight segment. Call
// Unpin (typically right after the segment has been sealed into a snapshot
// manifest, or when the write is aborted) to release it.
//
// The returned path is the absolute path of the segment file inside the
// storage directory.
func (m *Manager) NewSegment() (SegmentID, string, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return "", "", ErrClosed
	}

	id, err := m.allocateSegmentIDLocked()
	if err != nil {
		return "", "", err
	}
	path := segmentPath(m.root, id)

	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o644)
	if err != nil {
		return "", "", err
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		_ = os.Remove(path)
		return "", "", err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(path)
		return "", "", err
	}
	if err := syncDir(filepath.Dir(path)); err != nil {
		_ = os.Remove(path)
		return "", "", err
	}

	if err := m.graph.AddSegment(id); err != nil {
		_ = os.Remove(path)
		return "", "", err
	}
	m.pins[id]++
	return id, path, nil
}

// AttachSegment registers an externally created segment file with the
// Manager. The file must already exist inside the segments directory. The
// segment is pinned on return and must be unpinned once sealed into a
// snapshot or discarded.
func (m *Manager) AttachSegment(id SegmentID) error {
	if err := validateSegmentID(id); err != nil {
		return err
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return ErrClosed
	}
	if _, err := os.Stat(segmentPath(m.root, id)); err != nil {
		return err
	}
	if err := m.graph.AddSegment(id); err != nil && !errors.Is(err, ErrSegmentExists) {
		return err
	}
	m.pins[id]++
	return nil
}

// Pin acquires an explicit protection pin on a segment. Pinned segments are
// never deleted by GC even when no live snapshot references them; pins are
// reference counted and must be paired with Unpin.
func (m *Manager) Pin(id SegmentID) error {
	if err := validateSegmentID(id); err != nil {
		return err
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return ErrClosed
	}
	if _, err := m.graph.ReferenceCount(id); err != nil {
		return err
	}
	m.pins[id]++
	return nil
}

// Unpin releases one protection pin. The last pin removal does not delete
// the segment by itself; the next GC pass (or a Release-triggered cascade)
// reclaims it if nothing references it.
func (m *Manager) Unpin(id SegmentID) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return ErrClosed
	}
	count, ok := m.pins[id]
	if !ok || count == 0 {
		return fmt.Errorf("snapline: segment %q is not pinned", id)
	}
	if count == 1 {
		delete(m.pins, id)
	} else {
		m.pins[id] = count - 1
	}
	return nil
}

// PinCount returns the current number of protection pins held on a segment.
func (m *Manager) PinCount(id SegmentID) (int, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return 0, ErrClosed
	}
	if _, err := m.graph.ReferenceCount(id); err != nil {
		return 0, err
	}
	return m.pins[id], nil
}

// PinnedSegments returns the sorted IDs of segments currently holding at
// least one pin.
func (m *Manager) PinnedSegments() []SegmentID {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make([]SegmentID, 0, len(m.pins))
	for id, count := range m.pins {
		if count > 0 {
			out = append(out, id)
		}
	}
	sortSegments(out)
	return out
}

// SegmentPath returns the absolute on-disk path of a segment file.
func (m *Manager) SegmentPath(id SegmentID) (string, error) {
	if err := validateSegmentID(id); err != nil {
		return "", err
	}
	return segmentPath(m.root, id), nil
}

// HasSegment reports whether the Manager currently tracks a segment.
func (m *Manager) HasSegment(id SegmentID) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	_, err := m.graph.ReferenceCount(id)
	return err == nil
}

// CreateSnapshot commits a root snapshot or clone whose manifest is the
// given segments. The snapshot manifest is durably persisted before the
// method returns, and every manifest segment gains a graph reference that
// protects it until Release.
//
// An empty parentID creates a root snapshot; otherwise a live parent
// snapshot is required and the supplied manifest is expected to contain the
// parent's full flattened segment list plus any newly added segments.
func (m *Manager) CreateSnapshot(id SnapshotID, parentID SnapshotID, segments []SegmentID) error {
	if err := validateSnapshotID(id); err != nil {
		return err
	}
	if parentID != "" {
		if err := validateSnapshotID(parentID); err != nil {
			return err
		}
	}
	for _, segID := range segments {
		if err := validateSegmentID(segID); err != nil {
			return err
		}
	}

	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return ErrClosed
	}

	// Persist first: if the process crashes between the rename and the
	// in-memory graph update, reconciliation reattaches the manifest.
	man := manifest{
		Version:  manifestVersion,
		ID:       id,
		Parent:   parentID,
		Segments: append([]SegmentID(nil), segments...),
	}
	if err := atomicWriteJSON(manifestPath(m.root, id), man); err != nil {
		return err
	}
	if err := m.graph.AddSnapshot(id, parentID, segments); err != nil {
		return err
	}
	return nil
}

// Release destroys a live snapshot. Its manifest file is deleted durably,
// graph references are dropped, and every segment that loses its final
// reference is physically reclaimed in the same cascading pass unless it is
// pinned.
func (m *Manager) Release(id SnapshotID) (GCResult, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return GCResult{}, ErrClosed
	}

	// Drop graph references before removing the manifest. A crash after
	// this point but before the unlink leaves a stale manifest on disk;
	// reconciliation reattaches it as a released vertex and its segments
	// are reclaimed normally, whereas deleting the manifest first could
	// resurrect a snapshot the caller considered destroyed.
	orphaned, err := m.graph.Release(id)
	if err != nil {
		return GCResult{}, err
	}
	if _, err := removeFileAndSync(manifestPath(m.root, id)); err != nil {
		return GCResult{}, err
	}
	return m.deleteOrphansLocked(orphaned)
}

// GC runs one explicit garbage-collection pass over every segment known to
// the graph. Segments that are referenced by a live snapshot or protected
// by a pin are skipped; orphan segment files are deleted durably and their
// graph entries removed.
func (m *Manager) GC() (GCResult, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return GCResult{}, ErrClosed
	}
	return m.deleteOrphansLocked(m.graph.OrphanSegments())
}

// deleteOrphansLocked deletes the backing file and graph entry of every
// segment that is still orphan at deletion time. Pinned segments are
// skipped. Callers must hold m.mu, which guarantees no snapshot operation
// can interleave between the protection check and the unlink.
func (m *Manager) deleteOrphansLocked(candidates []SegmentID) (GCResult, error) {
	result := GCResult{}
	for _, id := range candidates {
		if m.pins[id] > 0 {
			continue
		}
		// Re-check against the live graph: candidates are computed under
		// the same lock, but this keeps the invariant explicit and makes
		// the deletion path safe to call from any candidate source.
		refs, err := m.graph.ReferenceCount(id)
		if errors.Is(err, ErrSegmentNotFound) {
			continue
		}
		if err != nil {
			return result, err
		}
		if refs > 0 {
			continue
		}
		existed, err := removeFileAndSync(segmentPath(m.root, id))
		if err != nil {
			return result, err
		}
		if err := m.graph.RemoveSegment(id); err != nil {
			return result, err
		}
		if existed {
			result.Segments = append(result.Segments, id)
		} else {
			result.Missing = append(result.Missing, id)
		}
	}
	return result, nil
}

var segmentCounter uint64

// allocateSegmentIDLocked mints a collision-free, filesystem-safe segment
// ID. Callers must hold m.mu.
func (m *Manager) allocateSegmentIDLocked() (SegmentID, error) {
	for range 16 {
		next := atomic.AddUint64(&segmentCounter, 1)
		id := SegmentID(fmt.Sprintf("seg-%d-%d", time.Now().UnixNano(), next))
		if err := validateSegmentID(id); err != nil {
			return "", err
		}
		if _, err := m.graph.ReferenceCount(id); errors.Is(err, ErrSegmentNotFound) {
			if _, statErr := os.Stat(segmentPath(m.root, id)); errors.Is(statErr, os.ErrNotExist) {
				return id, nil
			}
		}
	}
	return "", fmt.Errorf("snapline: could not allocate a unique segment id")
}

// startReaper launches the background GC goroutine. Callers must not hold
// m.mu.
func (m *Manager) startReaper(interval time.Duration) {
	ctx, cancel := context.WithCancel(context.Background())
	state := &reaperState{
		interval: interval,
		cancel:   cancel,
		done:     make(chan struct{}),
	}
	m.mu.Lock()
	m.reaper = state
	m.mu.Unlock()

	go func() {
		defer close(state.done)
		ticker := time.NewTicker(interval)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				_, _ = m.GC()
			}
		}
	}()
}
