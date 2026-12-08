// Package snapline provides a snapshot lineage graph, reference-protected
// segment lifecycle management and crash-recovery reconciliation for a local
// storage engine that serves point-in-time read-only clone snapshots.
//
// A storage engine writes immutable data segments and groups them into
// snapshots. Every clone snapshot records the full, flattened list of
// segments that make up its view, including all segments inherited from its
// parent chain. A segment may therefore be referenced by many snapshots at
// once.
//
// The core invariant enforced by this package is:
//
//	A segment is eligible for physical deletion only when no live snapshot
//	references it (directly or through any ancestor chain) and no caller
//	holds an explicit pin on it.
//
// Releasing a snapshot decrements the reference counts of every segment in
// its manifest; segments whose last reference disappears are reported back to
// the caller so that a single round of segment-file deletion reclaims an
// entire cascade of data that became unreachable at once.
package snapline

import (
	"errors"
	"sort"
	"sync"
)

// SnapshotID identifies a snapshot or clone within a lineage graph.
type SnapshotID string

// SegmentID identifies an immutable data segment within a storage directory.
type SegmentID string

// Errors returned by graph operations.
var (
	// ErrSnapshotExists is returned when registering a snapshot whose ID is
	// already present, including IDs of released snapshots.
	ErrSnapshotExists = errors.New("snapline: snapshot id already exists")

	// ErrSnapshotNotFound is returned when an operation references a
	// snapshot that was never registered.
	ErrSnapshotNotFound = errors.New("snapline: snapshot not found")

	// ErrSnapshotReleased is returned when an operation requires a live
	// snapshot but the snapshot has already been released.
	ErrSnapshotReleased = errors.New("snapline: snapshot has been released")

	// ErrParentNotFound is returned when registering a clone whose parent
	// snapshot is unknown to the graph.
	ErrParentNotFound = errors.New("snapline: parent snapshot not found")

	// ErrParentReleased is returned when registering a clone whose parent
	// snapshot has already been released.
	ErrParentReleased = errors.New("snapline: parent snapshot has been released")

	// ErrSegmentExists is returned when registering a segment whose ID is
	// already known to the graph.
	ErrSegmentExists = errors.New("snapline: segment id already exists")

	// ErrSegmentNotFound is returned when an operation references a
	// segment that is unknown to the graph.
	ErrSegmentNotFound = errors.New("snapline: segment not found")

	// ErrEmptySnapshot is returned when registering a snapshot with no
	// segments at all.
	ErrEmptySnapshot = errors.New("snapline: snapshot manifest must contain at least one segment")

	// ErrManifestSegmentMissing is returned when a snapshot manifest
	// references a segment that has not been registered with the graph.
	ErrManifestSegmentMissing = errors.New("snapline: snapshot manifest references an unknown segment")
)

// ReferenceError reports an attempt to remove a segment that is still
// referenced by one or more live snapshots.
type ReferenceError struct {
	Segment    SegmentID
	References int
}

func (e *ReferenceError) Error() string {
	return "snapline: segment is still referenced by snapshots"
}

// segNode tracks a segment and the set of live snapshots referencing it.
type segNode struct {
	id        SegmentID
	refs      int
	referrers map[SnapshotID]struct{}
}

// snapNode records one vertex of the snapshot lineage graph.
//
// Released vertices are retained so that the full lineage, including every
// historical clone relationship, remains inspectable after deletion.
type snapNode struct {
	id       SnapshotID
	parent   SnapshotID
	children map[SnapshotID]struct{}
	segments []SegmentID
	alive    bool
}

// SnapshotInfo is an immutable view of a snapshot vertex.
type SnapshotInfo struct {
	// ID is the snapshot identifier.
	ID SnapshotID

	// Parent is the identifier of the snapshot this one was cloned from.
	// It is empty for root snapshots.
	Parent SnapshotID

	// Segments is the flattened manifest: every segment that makes up the
	// snapshot view, including inherited segments.
	Segments []SegmentID

	// Alive reports whether the snapshot still holds its segment references.
	Alive bool

	// Children are the snapshots that were cloned directly from this one.
	Children []SnapshotID
}

// SegmentInfo is an immutable view of a segment vertex.
type SegmentInfo struct {
	// ID is the segment identifier.
	ID SegmentID

	// References is the number of live snapshots whose manifests contain
	// the segment. It is zero for orphan segments.
	References int

	// Referrers are the live snapshots referencing the segment.
	Referrers []SnapshotID
}

// Graph is a concurrency-safe in-memory snapshot lineage graph with
// reference-counted segment protection.
//
// All mutating operations are serialised; read operations use a read lock and
// return defensive copies, so callers may retain the returned slices safely.
type Graph struct {
	mu        sync.RWMutex
	snapshots map[SnapshotID]*snapNode
	segments  map[SegmentID]*segNode
}

// NewGraph creates an empty lineage graph.
func NewGraph() *Graph {
	return &Graph{
		snapshots: make(map[SnapshotID]*snapNode),
		segments:  make(map[SegmentID]*segNode),
	}
}

// AddSegment registers a data segment with the graph. A registered segment
// starts with zero references and becomes protected as soon as a snapshot
// manifest references it.
func (g *Graph) AddSegment(id SegmentID) error {
	if id == "" {
		return ErrSegmentNotFound
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	if _, ok := g.segments[id]; ok {
		return ErrSegmentExists
	}
	g.segments[id] = &segNode{id: id, referrers: make(map[SnapshotID]struct{})}
	return nil
}

// RemoveSegment removes an orphan segment (a segment with no referencing
// snapshots) from the graph. It returns ErrSegmentNotFound if the segment is
// unknown and a *ReferenceError if live snapshots still reference it.
func (g *Graph) RemoveSegment(id SegmentID) error {
	g.mu.Lock()
	defer g.mu.Unlock()
	node, ok := g.segments[id]
	if !ok {
		return ErrSegmentNotFound
	}
	if node.refs != 0 {
		return &ReferenceError{Segment: id, References: node.refs}
	}
	delete(g.segments, id)
	return nil
}

// AddSnapshot registers a root snapshot or a clone.
//
// A root snapshot has an empty parentID. A clone must name a live parent;
// the manifest is expected to be the parent's flattened manifest plus any
// segments added by the clone. Every segment in the manifest must already be
// registered, and the manifest must be non-empty.
//
// On success the reference count of every manifest segment is incremented and
// the segment is protected until the snapshot is released.
func (g *Graph) AddSnapshot(id SnapshotID, parentID SnapshotID, segments []SegmentID) error {
	if id == "" {
		return ErrSnapshotNotFound
	}
	if len(segments) == 0 {
		return ErrEmptySnapshot
	}

	g.mu.Lock()
	defer g.mu.Unlock()

	if _, ok := g.snapshots[id]; ok {
		return ErrSnapshotExists
	}
	if parentID != "" {
		parent, ok := g.snapshots[parentID]
		if !ok {
			return ErrParentNotFound
		}
		if !parent.alive {
			return ErrParentReleased
		}
	}

	manifest := make([]SegmentID, len(segments))
	for i, segID := range segments {
		node, ok := g.segments[segID]
		if !ok {
			return ErrManifestSegmentMissing
		}
		manifest[i] = segID
		node.refs++
		node.referrers[id] = struct{}{}
	}

	node := &snapNode{
		id:       id,
		parent:   parentID,
		children: make(map[SnapshotID]struct{}),
		segments: manifest,
		alive:    true,
	}
	g.snapshots[id] = node
	if parentID != "" {
		g.snapshots[parentID].children[id] = struct{}{}
	}
	return nil
}

// Release releases a live snapshot, decrementing the reference counts of all
// segments in its manifest. It returns the sorted list of segments that lost
// their final reference with this release and are therefore orphaned; those
// segments stay in the graph until RemoveSegment is called.
//
// Releasing a snapshot that still has live clones is allowed: the shared
// segments remain protected because the clones hold their own references.
// When the last clone in a chain is released, any already-released ancestors
// are accounted for in the same cascade.
func (g *Graph) Release(id SnapshotID) (orphaned []SegmentID, err error) {
	g.mu.Lock()
	defer g.mu.Unlock()

	node, ok := g.snapshots[id]
	if !ok {
		return nil, ErrSnapshotNotFound
	}
	if !node.alive {
		return nil, ErrSnapshotReleased
	}

	node.alive = false

	var cascade []SnapshotID
	for head := node; head != nil; {
		cascade = append(cascade, head.id)
		if head.parent == "" {
			break
		}
		parent, ok := g.snapshots[head.parent]
		if !ok || parent.alive {
			break
		}
		head = parent
	}

	// Walk the chain of dead nodes from the released snapshot down to its
	// root. Each node only drops the references it uniquely owns: segments
	// already covered by a child manifest are skipped because the child
	// dropped them in an earlier iteration, which keeps every segment
	// decremented exactly once per snapshot reference.
	seen := make(map[SegmentID]struct{})
	covered := make(map[SegmentID]struct{})
	for _, snapID := range cascade {
		released := g.snapshots[snapID]
		for _, segID := range released.segments {
			if _, ok := covered[segID]; ok {
				continue
			}
			covered[segID] = struct{}{}
			seg := g.segments[segID]
			delete(seg.referrers, snapID)
			seg.refs--
			if seg.refs == 0 {
				seen[segID] = struct{}{}
			}
		}
	}

	for segID := range seen {
		orphaned = append(orphaned, segID)
	}
	sortSegments(orphaned)
	return orphaned, nil
}

// Snapshot returns a defensive-copy view of a snapshot vertex, including
// released vertices retained for lineage inspection.
func (g *Graph) Snapshot(id SnapshotID) (SnapshotInfo, error) {
	g.mu.RLock()
	defer g.mu.RUnlock()
	node, ok := g.snapshots[id]
	if !ok {
		return SnapshotInfo{}, ErrSnapshotNotFound
	}
	return g.snapshotInfoLocked(node), nil
}

// SnapshotSegments returns the flattened manifest of a snapshot.
func (g *Graph) SnapshotSegments(id SnapshotID) ([]SegmentID, error) {
	g.mu.RLock()
	defer g.mu.RUnlock()
	node, ok := g.snapshots[id]
	if !ok {
		return nil, ErrSnapshotNotFound
	}
	return append([]SegmentID(nil), node.segments...), nil
}

// SnapshotAlive reports whether a snapshot is currently live.
func (g *Graph) SnapshotAlive(id SnapshotID) (bool, error) {
	g.mu.RLock()
	defer g.mu.RUnlock()
	node, ok := g.snapshots[id]
	if !ok {
		return false, ErrSnapshotNotFound
	}
	return node.alive, nil
}

// Snapshots returns views of all snapshot vertices, live and released, in
// identifier order.
func (g *Graph) Snapshots() []SnapshotInfo {
	g.mu.RLock()
	defer g.mu.RUnlock()
	ids := make([]SnapshotID, 0, len(g.snapshots))
	for id := range g.snapshots {
		ids = append(ids, id)
	}
	sort.Slice(ids, func(i, j int) bool { return ids[i] < ids[j] })
	out := make([]SnapshotInfo, 0, len(ids))
	for _, id := range ids {
		out = append(out, g.snapshotInfoLocked(g.snapshots[id]))
	}
	return out
}

// Lineage returns the ancestor chain of a snapshot, starting with the
// snapshot itself and ending at its root.
func (g *Graph) Lineage(id SnapshotID) ([]SnapshotID, error) {
	g.mu.RLock()
	defer g.mu.RUnlock()
	node, ok := g.snapshots[id]
	if !ok {
		return nil, ErrSnapshotNotFound
	}
	var chain []SnapshotID
	for node != nil {
		chain = append(chain, node.id)
		if node.parent == "" {
			break
		}
		node = g.snapshots[node.parent]
	}
	return chain, nil
}

// Segment returns a defensive-copy view of a segment vertex.
func (g *Graph) Segment(id SegmentID) (SegmentInfo, error) {
	g.mu.RLock()
	defer g.mu.RUnlock()
	node, ok := g.segments[id]
	if !ok {
		return SegmentInfo{}, ErrSegmentNotFound
	}
	return g.segmentInfoLocked(node), nil
}

// Segments returns views of every segment known to the graph in identifier
// order, including orphan segments awaiting removal.
func (g *Graph) Segments() []SegmentInfo {
	g.mu.RLock()
	defer g.mu.RUnlock()
	ids := make([]SegmentID, 0, len(g.segments))
	for id := range g.segments {
		ids = append(ids, id)
	}
	sortSegments(ids)
	out := make([]SegmentInfo, 0, len(ids))
	for _, id := range ids {
		out = append(out, g.segmentInfoLocked(g.segments[id]))
	}
	return out
}

// IsProtected reports whether at least one live snapshot references the
// segment. Unknown segments are not protected.
func (g *Graph) IsProtected(id SegmentID) bool {
	g.mu.RLock()
	defer g.mu.RUnlock()
	node, ok := g.segments[id]
	return ok && node.refs > 0
}

// ReferenceCount returns the number of live snapshots referencing a segment.
func (g *Graph) ReferenceCount(id SegmentID) (int, error) {
	g.mu.RLock()
	defer g.mu.RUnlock()
	node, ok := g.segments[id]
	if !ok {
		return 0, ErrSegmentNotFound
	}
	return node.refs, nil
}

// ProtectedSegments returns the sorted IDs of every segment referenced by at
// least one live snapshot.
func (g *Graph) ProtectedSegments() []SegmentID {
	g.mu.RLock()
	defer g.mu.RUnlock()
	var out []SegmentID
	for id, node := range g.segments {
		if node.refs > 0 {
			out = append(out, id)
		}
	}
	sortSegments(out)
	return out
}

// OrphanSegments returns the sorted IDs of every registered segment that no
// live snapshot references.
func (g *Graph) OrphanSegments() []SegmentID {
	g.mu.RLock()
	defer g.mu.RUnlock()
	var out []SegmentID
	for id, node := range g.segments {
		if node.refs == 0 {
			out = append(out, id)
		}
	}
	sortSegments(out)
	return out
}

func (g *Graph) snapshotInfoLocked(node *snapNode) SnapshotInfo {
	children := make([]SnapshotID, 0, len(node.children))
	for childID := range node.children {
		children = append(children, childID)
	}
	sort.Slice(children, func(i, j int) bool { return children[i] < children[j] })
	return SnapshotInfo{
		ID:       node.id,
		Parent:   node.parent,
		Segments: append([]SegmentID(nil), node.segments...),
		Alive:    node.alive,
		Children: children,
	}
}

func (g *Graph) segmentInfoLocked(node *segNode) SegmentInfo {
	referrers := make([]SnapshotID, 0, len(node.referrers))
	for snapID := range node.referrers {
		referrers = append(referrers, snapID)
	}
	sort.Slice(referrers, func(i, j int) bool { return referrers[i] < referrers[j] })
	return SegmentInfo{
		ID:         node.id,
		References: node.refs,
		Referrers:  referrers,
	}
}

func sortSegments(ids []SegmentID) {
	sort.Slice(ids, func(i, j int) bool { return ids[i] < ids[j] })
}
