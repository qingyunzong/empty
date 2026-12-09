// Package sweep is the crash handoff between the causal cleanup log and the
// hierarchical version manifest/physical segment store.
//
// The recovery rule is intentionally conservative: a durable KindBatch record
// is a reclamation decision and its exact (key, version) pairs are fenced even
// if the manifest still references them. Each batch is physically reclaimed
// idempotently, incorporated into an atomically replaced manifest, and then
// marked complete in the log.
package sweep

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"

	"prescreen.local/ps-28ebbc6b6b/barrier"
	"prescreen.local/ps-28ebbc6b6b/cleanuplog"
)

// ManifestName is the atomic hierarchical manifest file name.
const ManifestName = "manifest.json"

// Ref is one version reference in a hierarchy layer.
type Ref struct {
	Key               string `json:"key"`
	Version           uint64 `json:"version"`
	Layer             string `json:"layer"`
	Offset            int64  `json:"offset,omitempty"`
	FrameSize         int    `json:"frame_size,omitempty"`
	ExpiresAtUnixNano int64  `json:"expires_at_unix_nano,omitempty"`
	CreatedAtUnixNano int64  `json:"created_at_unix_nano,omitempty"`
	Logical           uint64 `json:"logical,omitempty"`
	Digest            string `json:"digest,omitempty"`
}

// Layer describes one physical hierarchy segment.
type Layer struct {
	ID          string `json:"id"`
	Path        string `json:"path"`
	RecordCount int    `json:"record_count"`
	Size        int64  `json:"size"`
	Checksum    string `json:"checksum,omitempty"`
}

// Manifest is the durable hierarchical version inventory.
type Manifest struct {
	Revision          uint64           `json:"revision"`
	CleanupSeq        uint64           `json:"cleanup_seq"`
	AppliedBatches    []uint64         `json:"applied_batches,omitempty"`
	Layers            []Layer          `json:"layers"`
	Entries           map[string][]Ref `json:"entries"`
	UpdatedAtUnixNano int64            `json:"updated_at_unix_nano"`
}

// NewManifest returns an initialized empty manifest.
func NewManifest() *Manifest {
	return &Manifest{Entries: map[string][]Ref{}}
}

// Ensure initializes nil maps and slices.
func (m *Manifest) Ensure() {
	if m.Entries == nil {
		m.Entries = map[string][]Ref{}
	}
	if m.AppliedBatches == nil {
		m.AppliedBatches = []uint64{}
	}
	if m.Layers == nil {
		m.Layers = []Layer{}
	}
}

// HasBatch reports whether batchSeq was incorporated into this manifest.
func (m *Manifest) HasBatch(batchSeq uint64) bool {
	for _, seq := range m.AppliedBatches {
		if seq == batchSeq {
			return true
		}
	}
	return false
}

// ApplyReclaim removes exact reclaimed references, merges rewritten layers, and
// records the batch as applied.
func (m *Manifest) ApplyReclaim(items []cleanuplog.Item, updatedLayers map[string]Layer, batchSeq uint64) {
	m.Ensure()

	removed := make(map[string]map[uint64]struct{})
	for _, item := range items {
		if removed[item.Key] == nil {
			removed[item.Key] = map[uint64]struct{}{}
		}
		removed[item.Key][item.Version] = struct{}{}
	}

	for key, refs := range m.Entries {
		removedVersions := removed[key]
		if len(removedVersions) == 0 {
			continue
		}
		kept := make([]Ref, 0, len(refs))
		for _, ref := range refs {
			if _, ok := removedVersions[ref.Version]; ok {
				continue
			}
			kept = append(kept, ref)
		}
		if len(kept) == 0 {
			delete(m.Entries, key)
		} else {
			m.Entries[key] = kept
		}
	}

	mergeLayerUpdates(m, updatedLayers)

	if batchSeq != 0 && !m.HasBatch(batchSeq) {
		m.AppliedBatches = append(m.AppliedBatches, batchSeq)
		sort.Slice(m.AppliedBatches, func(i, j int) bool { return m.AppliedBatches[i] < m.AppliedBatches[j] })
	}
	if batchSeq > m.CleanupSeq {
		m.CleanupSeq = batchSeq
	}
	m.Revision++
}

func mergeLayerUpdates(m *Manifest, updatedLayers map[string]Layer) {
	for id, layer := range updatedLayers {
		replaced := false
		for i := range m.Layers {
			if m.Layers[i].ID == id {
				m.Layers[i] = layer
				replaced = true
				break
			}
		}
		if !replaced {
			m.Layers = append(m.Layers, layer)
		}
	}
	sort.Slice(m.Layers, func(i, j int) bool { return m.Layers[i].ID < m.Layers[j].ID })
}

// LoadManifest reads and validates the atomic manifest file. A missing file is
// represented as an empty manifest.
func LoadManifest(path string) (*Manifest, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		if errors.Is(err, fs.ErrNotExist) {
			return NewManifest(), nil
		}
		return nil, err
	}

	var manifest Manifest
	if err := json.Unmarshal(data, &manifest); err != nil {
		return nil, fmt.Errorf("sweep: decode manifest: %w", err)
	}
	manifest.Ensure()
	return &manifest, nil
}

// SaveManifest atomically replaces the manifest and fsyncs its directory.
func SaveManifest(path string, manifest *Manifest) error {
	manifest.Ensure()
	manifest.UpdatedAtUnixNano = time.Now().UnixNano()
	data, err := json.MarshalIndent(manifest, "", "  ")
	if err != nil {
		return err
	}
	return WriteFileAtomic(path, data, 0o644)
}

// WriteFileAtomic writes data to a temp file, fsyncs it, renames it into place,
// and fsyncs the containing directory.
func WriteFileAtomic(path string, data []byte, perm os.FileMode) error {
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}

	tmp, err := os.CreateTemp(dir, ".atomic-*.tmp")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpName)
		}
	}()

	if err := tmp.Chmod(perm); err != nil {
		_ = tmp.Close()
		return err
	}
	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpName, path); err != nil {
		return err
	}
	cleanup = false
	return SyncDir(dir)
}

// SyncDir fsyncs a directory so renames and file creation survive power loss.
func SyncDir(dir string) error {
	file, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer file.Close()
	return file.Sync()
}

// Fence maps key -> exact version -> cleanup batch sequence.
type Fence map[string]map[uint64]uint64

// BuildFences constructs the exact anti-resurrection fence from batch records.
func BuildFences(records []cleanuplog.Record) Fence {
	fence := Fence{}
	for _, record := range records {
		if record.Kind != cleanuplog.KindBatch {
			continue
		}
		for _, item := range record.Items {
			if fence[item.Key] == nil {
				fence[item.Key] = map[uint64]uint64{}
			}
			fence[item.Key][item.Version] = record.Seq
		}
	}
	return fence
}

// Reaped reports whether an exact key/version has a durable cleanup fence.
func (f Fence) Reaped(key string, version uint64) (uint64, bool) {
	versions, ok := f[key]
	if !ok {
		return 0, false
	}
	seq, ok := versions[version]
	return seq, ok
}

// Reclaimer performs idempotent physical removal of exact versions.
type Reclaimer interface {
	ReclaimItems(ctx context.Context, items []cleanuplog.Item) (map[string]Layer, error)
}

// Coordinator orders cleanup log records, manifest updates and crash recovery.
type Coordinator struct {
	dir     string
	log     *cleanuplog.Log
	barrier *barrier.Barrier
	mu      sync.Mutex
}

// Open opens the cleanup log and restores the logical barrier high-water.
func Open(dir string) (*Coordinator, []cleanuplog.Record, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, nil, err
	}
	log, err := cleanuplog.Open(filepath.Join(dir, "cleanup.log"))
	if err != nil {
		return nil, nil, err
	}
	records, err := log.ReadAll()
	if err != nil {
		_ = log.Close()
		return nil, nil, err
	}

	clockHighWater := uint64(0)
	batchHighWater := uint64(0)
	for _, record := range records {
		if record.Seq > clockHighWater {
			clockHighWater = record.Seq
		}
		if record.Kind == cleanuplog.KindBatch && record.Seq > batchHighWater {
			batchHighWater = record.Seq
		}
	}

	logicBarrier := barrier.New()
	logicBarrier.Clock().Restore(clockHighWater)
	logicBarrier.Advance(batchHighWater)

	return &Coordinator{dir: dir, log: log, barrier: logicBarrier}, records, nil
}

// Log returns the causal cleanup log.
func (c *Coordinator) Log() *cleanuplog.Log { return c.log }

// Barrier returns the monotonic logical barrier.
func (c *Coordinator) Barrier() *barrier.Barrier { return c.barrier }

// Reconcile replays every durable batch, performs missing physical sweeps and
// manifest commits, and appends missing completion records.
func (c *Coordinator) Reconcile(ctx context.Context, manifest *Manifest, reclaimer Reclaimer) (Fence, error) {
	c.mu.Lock()
	defer c.mu.Unlock()

	records, err := c.log.ReadAll()
	if err != nil {
		return nil, err
	}
	completed := make(map[uint64]bool)
	for _, record := range records {
		if record.Kind == cleanuplog.KindCompleted {
			completed[record.BatchSeq] = true
		}
	}

	for _, record := range records {
		if record.Kind != cleanuplog.KindBatch {
			continue
		}
		if err := ctx.Err(); err != nil {
			return BuildFences(records), err
		}

		updatedLayers, err := reclaimer.ReclaimItems(ctx, record.Items)
		if err != nil {
			return BuildFences(records), fmt.Errorf("sweep: reclaim batch %d: %w", record.Seq, err)
		}

		if !manifest.HasBatch(record.Seq) {
			manifest.ApplyReclaim(record.Items, updatedLayers, record.Seq)
			if err := SaveManifest(filepath.Join(c.dir, ManifestName), manifest); err != nil {
				return BuildFences(records), fmt.Errorf("sweep: save manifest for batch %d: %w", record.Seq, err)
			}
		} else {
			mergeLayerUpdates(manifest, updatedLayers)
		}

		if !completed[record.Seq] {
			if _, err := c.log.Append(cleanuplog.Record{
				Kind:             cleanuplog.KindCompleted,
				BatchSeq:         record.Seq,
				ManifestRevision: manifest.Revision,
			}); err != nil {
				return BuildFences(records), fmt.Errorf("sweep: append completion for batch %d: %w", record.Seq, err)
			}
			completed[record.Seq] = true
		}
		c.barrier.Advance(record.Seq)
	}

	return BuildFences(records), nil
}

// Commit durably appends a new batch decision, physically reclaims its exact
// versions, atomically updates the manifest, and appends completion.
func (c *Coordinator) Commit(ctx context.Context, items []cleanuplog.Item, manifest *Manifest, reclaimer Reclaimer) (cleanuplog.Record, error) {
	c.mu.Lock()
	defer c.mu.Unlock()

	if len(items) == 0 {
		return cleanuplog.Record{}, errors.New("sweep: cannot commit an empty cleanup batch")
	}

	stamp := c.barrier.Issue()
	record, err := c.log.Append(cleanuplog.Record{
		Kind:    cleanuplog.KindBatch,
		Logical: stamp.Logical,
		Items:   append([]cleanuplog.Item(nil), items...),
	})
	if err != nil {
		return cleanuplog.Record{}, err
	}
	c.barrier.Advance(record.Seq)

	updatedLayers, err := reclaimer.ReclaimItems(ctx, record.Items)
	if err != nil {
		return record, fmt.Errorf("sweep: reclaim batch %d: %w", record.Seq, err)
	}

	manifest.ApplyReclaim(record.Items, updatedLayers, record.Seq)
	if err := SaveManifest(filepath.Join(c.dir, ManifestName), manifest); err != nil {
		return record, fmt.Errorf("sweep: save manifest for batch %d: %w", record.Seq, err)
	}

	if _, err := c.log.Append(cleanuplog.Record{
		Kind:             cleanuplog.KindCompleted,
		BatchSeq:         record.Seq,
		ManifestRevision: manifest.Revision,
	}); err != nil {
		return record, fmt.Errorf("sweep: append completion for batch %d: %w", record.Seq, err)
	}
	c.barrier.Advance(record.Seq)
	return record, nil
}
