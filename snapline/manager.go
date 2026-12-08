package snapline

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

// GCResult reports what one garbage-collection pass deleted.
type GCResult struct {
	// Segments are segment IDs whose files and graph entries were removed.
	Segments []SegmentID

	// Missing are orphan segment IDs whose files were already absent;
	// their stale graph entries were still removed.
	Missing []SegmentID
}

// ReconcileReport is the result of scanning the storage directory against
// the lineage graph after a crash or when attaching to an existing
// directory.
type ReconcileReport struct {
	// OrphanedSegments are segment files on disk that no manifest and no
	// registered graph segment references. They are leftovers of writes
	// that never made it into a committed snapshot.
	OrphanedSegments []SegmentID

	// SweptSegments are orphan segment files that were physically deleted.
	// Empty when reconciliation ran in ReportOnly mode.
	SweptSegments []SegmentID

	// TempFiles are staging files left behind by interrupted atomic
	// writes; they are always safe to delete and are swept together with
	// orphaned segments.
	TempFiles []string

	// MissingSegments are graph or manifest segments whose backing files
	// are absent from disk.
	MissingSegments []SegmentID

	// ExtraManifests are manifest files loaded from disk that had no
	// corresponding in-memory graph entry. They are reattached as live
	// snapshots rather than discarded.
	ExtraManifests []SnapshotID

	// DanglingManifests are manifests whose parent manifest is missing.
	DanglingManifests []SnapshotID

	// CorruptManifests are manifest files that could not be parsed.
	CorruptManifests []string
}

// Healthy reports whether reconciliation found no damage that needs
// operator attention (missing segments or corrupt manifests).
func (r ReconcileReport) Healthy() bool {
	return len(r.MissingSegments) == 0 && len(r.CorruptManifests) == 0
}

func (r ReconcileReport) String() string {
	return fmt.Sprintf(
		"snapline reconcile: %d orphaned (%d swept), %d temp, %d missing segments, %d extra manifests, %d dangling manifests, %d corrupt manifests",
		len(r.OrphanedSegments), len(r.SweptSegments), len(r.TempFiles),
		len(r.MissingSegments), len(r.ExtraManifests),
		len(r.DanglingManifests), len(r.CorruptManifests),
	)
}

// Errors returned by Manager operations.
var (
	// ErrClosed is returned when a method is called on a closed Manager.
	ErrClosed = errors.New("snapline: manager is closed")

	// ErrPinned is returned when GC attempts a segment protected by an
	// explicit pin.
	ErrPinned = errors.New("snapline: segment is pinned")

	// ErrNoReconcile is returned when LastReconcile is called without a
	// reconciliation having run.
	ErrNoReconcile = errors.New("snapline: no reconciliation report available")
)

// Manager binds an in-memory lineage graph to a storage directory, adding
// durable snapshot manifests, physical segment-file deletion, explicit pins
// for in-flight writes, crash-recovery reconciliation and an optional
// background reaper.
//
// Every structural operation takes one serialising mutex, which makes the
// protection check and the physical unlink of a segment atomic relative to
// snapshot creation: a segment can never be deleted while a concurrent
// clone is acquiring a reference to it.
type Manager struct {
	root string

	mu             sync.Mutex
	graph          *Graph
	pins           map[SegmentID]int
	closed         bool
	reaper         *reaperState
	lastRC         *ReconcileReport
	rcMu           sync.RWMutex
	reportOnly     bool
	reaperInterval time.Duration
}

type reaperState struct {
	interval time.Duration
	cancel   context.CancelFunc
	done     chan struct{}
}

// Option customises a Manager opened with Open.
type Option func(*Manager)

// WithReconcileReportOnly keeps reconciliation in report-only mode:
// orphaned segment files and stale temp files are reported but not deleted.
func WithReconcileReportOnly() Option {
	return func(m *Manager) { m.reportOnly = true }
}

// WithReaper enables a background goroutine that runs GC at the given
// interval until Close. A non-positive interval disables the reaper.
func WithReaper(interval time.Duration) Option {
	return func(m *Manager) { m.reaperInterval = interval }
}

// Open opens (creating if necessary) a storage directory and reconciles it
// against any manifests and segment files left on disk.
//
// By default orphaned files from interrupted writes are swept during
// reconciliation; pass WithReconcileReportOnly to inspect the report via
// LastReconcile before deleting anything.
func Open(root string, opts ...Option) (*Manager, error) {
	m := &Manager{
		root:  root,
		graph: NewGraph(),
		pins:  make(map[SegmentID]int),
	}
	for _, opt := range opts {
		opt(m)
	}
	if err := ensureDirs(root); err != nil {
		return nil, err
	}
	report, err := m.reconcile(!m.reportOnly)
	if err != nil {
		return nil, err
	}
	m.setLastReconcile(report)
	if m.reaperInterval > 0 {
		m.startReaper(m.reaperInterval)
	}
	return m, nil
}

// Close stops the background reaper if one is running. It does not delete
// any data.
func (m *Manager) Close() error {
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return ErrClosed
	}
	m.closed = true
	r := m.reaper
	m.reaper = nil
	m.mu.Unlock()

	if r != nil {
		r.cancel()
		<-r.done
	}
	return nil
}

// Graph exposes the underlying lineage graph for read-side inspection. The
// graph remains owned by the Manager; callers must not mutate segment
// reference state through it while the Manager is running.
func (m *Manager) Graph() *Graph { return m.graph }

// Root returns the storage directory path.
func (m *Manager) Root() string { return m.root }

// LastReconcile returns the most recent reconciliation report.
func (m *Manager) LastReconcile() (ReconcileReport, error) {
	m.rcMu.RLock()
	defer m.rcMu.RUnlock()
	if m.lastRC == nil {
		return ReconcileReport{}, ErrNoReconcile
	}
	return *m.lastRC, nil
}

func (m *Manager) setLastReconcile(r ReconcileReport) {
	m.rcMu.Lock()
	m.lastRC = &r
	m.rcMu.Unlock()
}

// Reconcile rescans the storage directory against the graph. Pass
// sweep=true to physically delete orphaned segment files and stale temp
// files; pass false to produce a report only.
func (m *Manager) Reconcile(sweep bool) (ReconcileReport, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return ReconcileReport{}, ErrClosed
	}
	report, err := m.reconcile(sweep)
	if err != nil {
		return ReconcileReport{}, err
	}
	m.setLastReconcile(report)
	return report, nil
}

// reconcile performs the directory scan. Callers must hold m.mu.
func (m *Manager) reconcile(sweep bool) (ReconcileReport, error) {
	report := ReconcileReport{}

	segDir := filepath.Join(m.root, segmentsDirName)
	snapDir := filepath.Join(m.root, snapshotsDirName)

	// referenced accumulates every segment named by any manifest,
	// including salvageable references from corrupt ones.
	referenced := make(map[SegmentID]struct{})

	// Load every committed manifest. Two passes are needed because clones
	// may be serialized before their parents on disk.
	manifests := make(map[SnapshotID]manifest)
	entries, err := os.ReadDir(snapDir)
	if err != nil {
		return report, err
	}
	for _, entry := range entries {
		name := entry.Name()
		if entry.IsDir() {
			continue
		}
		if strings.HasSuffix(name, tempFileSuffix) {
			report.TempFiles = append(report.TempFiles, filepath.Join(snapDir, name))
			continue
		}
		if !strings.HasSuffix(name, manifestFileSuffix) {
			continue
		}
		loaded, err := readManifest(filepath.Join(snapDir, name))
		if err != nil {
			report.CorruptManifests = append(report.CorruptManifests, name)
			// Even an unparseable manifest may still reveal segment
			// references; salvage them so missing backing files are not
			// hidden from the report.
			for _, segID := range salvageManifestSegments(filepath.Join(snapDir, name)) {
				referenced[segID] = struct{}{}
			}
			continue
		}
		manifests[loaded.ID] = loaded
	}

	for _, man := range manifests {
		for _, segID := range man.Segments {
			referenced[segID] = struct{}{}
		}
	}

	// Scan segment files. Files that neither a manifest nor an existing
	// graph segment know about are crash orphans.
	knownSegments := make(map[SegmentID]struct{})
	for _, info := range m.graph.Segments() {
		knownSegments[info.ID] = struct{}{}
	}
	onDisk := make(map[SegmentID]struct{})
	segEntries, err := os.ReadDir(segDir)
	if err != nil {
		return report, err
	}
	for _, entry := range segEntries {
		name := entry.Name()
		if entry.IsDir() {
			continue
		}
		if strings.HasSuffix(name, tempFileSuffix) {
			report.TempFiles = append(report.TempFiles, filepath.Join(segDir, name))
			continue
		}
		if !strings.HasSuffix(name, segmentFileSuffix) {
			continue
		}
		id := SegmentID(strings.TrimSuffix(name, segmentFileSuffix))
		onDisk[id] = struct{}{}
		if _, ok := knownSegments[id]; !ok {
			if _, inUse := referenced[id]; inUse {
				continue
			}
			report.OrphanedSegments = append(report.OrphanedSegments, id)
		}
	}

	// Register graph entries for manifest segments whose backing files
	// exist; missing files stay out of the graph and are reported below.
	for segID := range referenced {
		if _, ok := onDisk[segID]; !ok {
			continue
		}
		if err := m.graph.AddSegment(segID); err != nil && !errors.Is(err, ErrSegmentExists) {
			return report, err
		}
	}

	// Reattach manifests that have no in-memory graph vertex yet, roots
	// before clones.
	pending := make(map[SnapshotID]manifest, len(manifests))
	for id, man := range manifests {
		pending[id] = man
	}
	for len(pending) > 0 {
		progress := false
		for id, man := range pending {
			if _, err := m.graph.SnapshotAlive(id); err == nil {
				delete(pending, id)
				progress = true
				continue
			}
			if man.Parent != "" {
				if _, ok := manifests[man.Parent]; !ok {
					report.DanglingManifests = append(report.DanglingManifests, id)
					delete(pending, id)
					progress = true
					continue
				}
				if _, err := m.graph.SnapshotAlive(man.Parent); err != nil {
					continue
				}
			}
			// A manifest whose backing segments are incomplete (for
			// example a stale manifest left by a crash during Release)
			// cannot be reattached as a live snapshot. Surface it instead
			// of failing the whole recovery.
			if !m.manifestSegmentsAvailableLocked(man) {
				report.DanglingManifests = append(report.DanglingManifests, id)
				delete(pending, id)
				progress = true
				continue
			}
			if err := m.graph.AddSnapshot(man.ID, man.Parent, man.Segments); err != nil {
				return report, err
			}
			report.ExtraManifests = append(report.ExtraManifests, id)
			delete(pending, id)
			progress = true
		}
		if !progress {
			for id := range pending {
				report.DanglingManifests = append(report.DanglingManifests, id)
				delete(pending, id)
			}
		}
	}

	// Segment referenced by the graph or any manifest (including
	// salvaged references from corrupt manifests) but missing on disk.
	for id := range referenced {
		if _, ok := onDisk[id]; !ok {
			report.MissingSegments = append(report.MissingSegments, id)
		}
	}
	for id := range knownSegments {
		if _, ok := onDisk[id]; !ok {
			report.MissingSegments = append(report.MissingSegments, id)
		}
	}
	report.MissingSegments = dedupeSegments(report.MissingSegments)

	if sweep {
		for _, id := range report.OrphanedSegments {
			existed, err := removeFileAndSync(segmentPath(m.root, id))
			if err != nil {
				return report, err
			}
			if existed {
				report.SweptSegments = append(report.SweptSegments, id)
			}
		}
		for _, tmp := range report.TempFiles {
			if _, err := removeFileAndSync(tmp); err != nil {
				return report, err
			}
		}
	}

	sortSnapshotIDs(report.ExtraManifests)
	sortSnapshotIDs(report.DanglingManifests)
	sortSegments(report.OrphanedSegments)
	sortSegments(report.SweptSegments)
	sortSegments(report.MissingSegments)
	sort.Strings(report.TempFiles)
	sort.Strings(report.CorruptManifests)
	return report, nil
}

func sortSnapshotIDs(ids []SnapshotID) {
	sort.Slice(ids, func(i, j int) bool { return ids[i] < ids[j] })
}

// manifestSegmentsAvailableLocked reports whether every segment named by a
// manifest has a registered graph entry (and therefore a backing file) at
// reconciliation time. Callers must hold m.mu.
func (m *Manager) manifestSegmentsAvailableLocked(man manifest) bool {
	for _, segID := range man.Segments {
		if _, err := m.graph.ReferenceCount(segID); err != nil {
			return false
		}
	}
	return true
}
