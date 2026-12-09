// Package expiryguard is an importable crash-safe TTL key-value engine.
//
// It composes three safety mechanisms:
//
//   - barrier.Monotonic logical stamps and cleanup fences;
//   - cleanuplog causal, fsynced cleanup decisions;
//   - sweep.Coordinator crash reconciliation between the log, atomic
//     hierarchical manifest and physical segment files.
//
// A durable cleanup batch fences exact key/version pairs before readers can
// observe them. Recovery replays the log and runs the sweep before Open returns,
// so a manifest left behind by an interrupted update can never expose an
// expired old version again.
package expiryguard

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-28ebbc6b6b/barrier"
	"prescreen.local/ps-28ebbc6b6b/cleanuplog"
	"prescreen.local/ps-28ebbc6b6b/sweep"
)

const cleanupBatchSize = 1024

var (
	// ErrNotFound means no live, non-fenced version is visible.
	ErrNotFound = errors.New("expiryguard: key not found or all versions expired/reaped")
	// ErrClosed means the engine has been closed.
	ErrClosed = errors.New("expiryguard: engine closed")
	// ErrLocked means another process holds the directory lock.
	ErrLocked = errors.New("expiryguard: engine directory is locked")
)

// Options configures an Engine.
type Options struct {
	// Dir contains the cleanup log, manifest, lock and segment directory.
	Dir string

	// Now supplies the time used for TTL evaluation. Defaults to time.Now.
	Now func() time.Time

	// MaxSegmentRecords rotates the active segment after this many records.
	// Zero uses the default.
	MaxSegmentRecords int

	// MaxSegmentBytes rotates the active segment after this many encoded bytes.
	// Zero uses the default.
	MaxSegmentBytes int64

	// DisableWriteSync skips fsync for ordinary version writes. Cleanup logs and
	// manifest/segment replacements remain durable.
	DisableWriteSync bool

	// crashHook is used by white-box crash-restart tests.
	crashHook func(stage string)
}

func (o Options) normalized() Options {
	if o.Now == nil {
		o.Now = time.Now
	}
	if o.MaxSegmentRecords <= 0 {
		o.MaxSegmentRecords = 8192
	}
	if o.MaxSegmentBytes <= 0 {
		o.MaxSegmentBytes = 64 << 20
	}
	return o
}

// Version is one indexed key version.
type Version struct {
	Version           uint64
	Logical           uint64
	Key               string
	Layer             string
	Value             []byte
	CreatedAt         time.Time
	ExpiresAt         time.Time
	ExpiresAtUnixNano int64
	Digest            string
	ReapedBy          uint64
}

// Expired reports whether the version has reached its absolute expiry.
func (v Version) Expired(now time.Time) bool {
	return v.ExpiresAtUnixNano != 0 && !now.Before(v.ExpiresAt)
}

// Entry is a readable point-query result.
type Entry struct {
	Key       string
	Version   uint64
	Value     []byte
	CreatedAt time.Time
	ExpiresAt time.Time
	Logical   uint64
}

// CleanupReport summarizes one Cleanup call.
type CleanupReport struct {
	Batches        int
	BatchSequences []uint64
	ItemsRemoved   int
	KeysTouched    int
	LastCleanupSeq uint64
}

// Stats is a consistency snapshot of engine metadata.
type Stats struct {
	Keys             int
	Versions         int
	CleanupFenceKeys int
	CleanupFenceVers int
	ManifestRevision uint64
	CleanupSeq       uint64
	Layers           int
}

// Engine is the importable local TTL key-value engine.
type Engine struct {
	opts        Options
	dir         string
	mu          sync.RWMutex
	closed      atomic.Bool
	lock        *fileLock
	coord       *sweep.Coordinator
	manifest    *sweep.Manifest
	store       *SegmentStore
	index       map[string][]Version
	fences      sweep.Fence
	nextVersion uint64
}

// Open opens or recovers an engine. All durable cleanup batches are reconciled
// and crash sweeps completed before Open returns.
func Open(opts Options) (*Engine, error) {
	opts = opts.normalized()
	if opts.Dir == "" {
		return nil, errors.New("expiryguard: Options.Dir is required")
	}
	if err := ensureDir(opts.Dir); err != nil {
		return nil, err
	}

	lock, err := acquireLock(filepathJoin(opts.Dir, "engine.lock"))
	if err != nil {
		return nil, err
	}

	engine := &Engine{
		opts:   opts,
		dir:    opts.Dir,
		index:  map[string][]Version{},
		fences: sweep.Fence{},
	}
	opened := false
	defer func() {
		if !opened {
			_ = lock.release()
		}
	}()
	engine.lock = lock

	var records []cleanuplog.Record
	engine.coord, records, err = sweep.Open(opts.Dir)
	if err != nil {
		return nil, err
	}

	engine.manifest, err = sweep.LoadManifest(filepathJoin(opts.Dir, sweep.ManifestName))
	if err != nil {
		return nil, err
	}

	engine.store, err = openSegmentStore(filepathJoin(opts.Dir, "segments"), opts)
	if err != nil {
		return nil, err
	}

	engine.fences = sweep.BuildFences(records)
	if _, err := engine.coord.Reconcile(context.Background(), engine.manifest, engine.store); err != nil {
		return nil, err
	}

	if err := engine.rebuildIndexLocked(); err != nil {
		return nil, err
	}

	maxVersion := uint64(0)
	for _, versions := range engine.index {
		for _, version := range versions {
			if version.Version > maxVersion {
				maxVersion = version.Version
			}
		}
	}
	for _, record := range records {
		for _, item := range record.Items {
			// Cleanup log is append-only and retains reaped version numbers.
			// Restoring this high-water prevents a reused version from being
			// hidden by an older exact-version fence.
			if item.Version > maxVersion {
				maxVersion = item.Version
			}
		}
	}
	engine.nextVersion = maxVersion

	engine.syncManifestInventoryLocked()
	if err := sweep.SaveManifest(filepathJoin(opts.Dir, sweep.ManifestName), engine.manifest); err != nil {
		return nil, err
	}

	opened = true
	return engine, nil
}

// Barrier exposes the monotonic logical barrier.
func (e *Engine) Barrier() *barrier.Barrier { return e.coord.Barrier() }

// CleanupLog exposes the causal persistent cleanup log.
func (e *Engine) CleanupLog() *cleanuplog.Log { return e.coord.Log() }

// Put stores a value with a relative TTL. A zero TTL means no expiry.
// It returns the globally monotonic version assigned to the write.
func (e *Engine) Put(key string, value []byte, ttl time.Duration) (uint64, error) {
	if ttl < 0 {
		return 0, errors.New("expiryguard: negative TTL")
	}
	var expiresAt time.Time
	if ttl > 0 {
		expiresAt = e.opts.Now().Add(ttl)
	}
	return e.put(key, value, expiresAt)
}

// PutWithExpiry stores a value with an absolute expiration instant.
func (e *Engine) PutWithExpiry(key string, value []byte, expiresAt time.Time) (uint64, error) {
	return e.put(key, value, expiresAt)
}

func (e *Engine) put(key string, value []byte, expiresAt time.Time) (uint64, error) {
	if key == "" {
		return 0, errors.New("expiryguard: empty key")
	}
	if e.closed.Load() {
		return 0, ErrClosed
	}

	e.mu.Lock()
	defer e.mu.Unlock()
	if e.closed.Load() {
		return 0, ErrClosed
	}

	now := e.opts.Now()
	e.nextVersion++
	version := e.nextVersion
	expiresNano := int64(0)
	if !expiresAt.IsZero() {
		expiresNano = expiresAt.UnixNano()
	}
	digest := digestVersion(key, version, value)
	record := VersionRecord{
		Key:               key,
		Version:           version,
		Logical:           e.coord.Barrier().Issue().Logical,
		CreatedAtUnixNano: now.UnixNano(),
		ExpiresAtUnixNano: expiresNano,
		Value:             cloneBytes(value),
		Digest:            digest,
	}
	stored, layerID, err := e.store.Append(record)
	if err != nil {
		return 0, err
	}

	indexed := Version{
		Version:           version,
		Logical:           record.Logical,
		Key:               key,
		Layer:             layerID,
		Value:             cloneBytes(value),
		CreatedAt:         time.Unix(0, record.CreatedAtUnixNano),
		ExpiresAt:         expiresAt,
		ExpiresAtUnixNano: expiresNano,
		Digest:            digest,
	}
	if stored.Offset == 0 && stored.FrameSize == 0 {
		// Append always returns frame metadata; this branch keeps zero values
		// explicit if a future store implementation omits them.
	}
	e.index[key] = append(e.index[key], indexed)

	e.manifest.Ensure()
	e.manifest.Layers = e.store.Layers()
	e.manifest.Entries[key] = append(e.manifest.Entries[key], sweep.Ref{
		Key:               key,
		Version:           version,
		Layer:             layerID,
		Offset:            stored.Offset,
		FrameSize:         stored.FrameSize,
		ExpiresAtUnixNano: expiresNano,
		CreatedAtUnixNano: record.CreatedAtUnixNano,
		Logical:           record.Logical,
		Digest:            digest,
	})
	return version, nil
}

// Get returns the newest visible live value for key. Expired and exact-fenced
// versions are skipped even if a stale manifest or segment still contains them.
func (e *Engine) Get(key string) ([]byte, error) {
	entry, err := e.GetEntry(key)
	if err != nil {
		return nil, err
	}
	return cloneBytes(entry.Value), nil
}

// GetEntry returns metadata and a copied value for the newest visible version.
func (e *Engine) GetEntry(key string) (Entry, error) {
	e.mu.RLock()
	defer e.mu.RUnlock()
	if e.closed.Load() {
		return Entry{}, ErrClosed
	}
	version, ok := e.lookupLocked(key)
	if !ok {
		return Entry{}, ErrNotFound
	}
	return Entry{
		Key:       key,
		Version:   version.Version,
		Value:     cloneBytes(version.Value),
		CreatedAt: version.CreatedAt,
		ExpiresAt: version.ExpiresAt,
		Logical:   version.Logical,
	}, nil
}

func (e *Engine) lookupLocked(key string) (Version, bool) {
	versions := e.index[key]
	now := e.opts.Now()
	for i := len(versions) - 1; i >= 0; i-- {
		version := versions[i]
		if _, reaped := e.fences.Reaped(key, version.Version); reaped {
			continue
		}
		if version.Expired(now) {
			continue
		}
		return version, true
	}
	return Version{}, false
}

// Snapshot returns a copied map of current visible live entries.
func (e *Engine) Snapshot() map[string]Entry {
	e.mu.RLock()
	defer e.mu.RUnlock()
	result := make(map[string]Entry, len(e.index))
	for key := range e.index {
		if version, ok := e.lookupLocked(key); ok {
			result[key] = Entry{
				Key:       key,
				Version:   version.Version,
				Value:     cloneBytes(version.Value),
				CreatedAt: version.CreatedAt,
				ExpiresAt: version.ExpiresAt,
				Logical:   version.Logical,
			}
		}
	}
	return result
}

// Cleanup selects all currently expired exact versions and commits causal cleanup
// batches through the log/manifest/sweep pipeline.
func (e *Engine) Cleanup(ctx context.Context) (CleanupReport, error) {
	if err := ctx.Err(); err != nil {
		return CleanupReport{}, err
	}

	e.mu.Lock()
	defer e.mu.Unlock()
	if e.closed.Load() {
		return CleanupReport{}, ErrClosed
	}

	now := e.opts.Now()
	items := make([]cleanuplog.Item, 0)
	keys := make(map[string]struct{})
	for key, versions := range e.index {
		for _, version := range versions {
			if !version.Expired(now) {
				continue
			}
			if _, reaped := e.fences.Reaped(key, version.Version); reaped {
				continue
			}
			items = append(items, cleanupItem(version))
			keys[key] = struct{}{}
		}
	}
	sortCleanupItems(items)

	report := CleanupReport{KeysTouched: len(keys)}
	for start := 0; start < len(items); start += cleanupBatchSize {
		end := start + cleanupBatchSize
		if end > len(items) {
			end = len(items)
		}
		batch := items[start:end]
		if err := ctx.Err(); err != nil {
			return report, err
		}

		e.syncManifestInventoryLocked()
		record, err := e.coord.Commit(ctx, batch, e.manifest, e.store)
		if record.Seq != 0 {
			e.addFencesLocked(batch, record.Seq)
			report.Batches++
			report.BatchSequences = append(report.BatchSequences, record.Seq)
			report.LastCleanupSeq = record.Seq
		}
		if err != nil {
			return report, err
		}
		e.removeVersionsLocked(batch)
		report.ItemsRemoved += len(batch)
	}
	return report, nil
}

// Delete physically reclaims every version of key through the same causal
// cleanup pipeline used for TTL expiration.
func (e *Engine) Delete(ctx context.Context, key string) (int, error) {
	if err := ctx.Err(); err != nil {
		return 0, err
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.closed.Load() {
		return 0, ErrClosed
	}

	versions := e.index[key]
	items := make([]cleanuplog.Item, 0, len(versions))
	for _, version := range versions {
		if _, reaped := e.fences.Reaped(key, version.Version); reaped {
			continue
		}
		items = append(items, cleanupItem(version))
	}
	if len(items) == 0 {
		return 0, nil
	}
	sortCleanupItems(items)

	e.syncManifestInventoryLocked()
	record, err := e.coord.Commit(ctx, items, e.manifest, e.store)
	if record.Seq != 0 {
		e.addFencesLocked(items, record.Seq)
	}
	if err != nil {
		return len(items), err
	}
	e.removeVersionsLocked(items)
	return len(items), nil
}

// Stats returns metadata counts for verification and observability.
func (e *Engine) Stats() Stats {
	e.mu.RLock()
	defer e.mu.RUnlock()
	stats := Stats{
		Keys:             len(e.index),
		ManifestRevision: e.manifest.Revision,
		CleanupSeq:       e.manifest.CleanupSeq,
		Layers:           len(e.store.Layers()),
	}
	for _, versions := range e.index {
		stats.Versions += len(versions)
	}
	for key, versions := range e.fences {
		if len(versions) > 0 {
			stats.CleanupFenceKeys++
			stats.CleanupFenceVers += len(versions)
		}
		_ = key
	}
	return stats
}

// Close durably saves the final manifest, closes segment/log files and releases
// the process lock.
func (e *Engine) Close() error {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.closed.Swap(true) {
		return nil
	}

	var errs []error
	e.syncManifestInventoryLocked()
	if err := sweep.SaveManifest(filepathJoin(e.dir, sweep.ManifestName), e.manifest); err != nil {
		errs = append(errs, err)
	}
	if err := e.store.Close(); err != nil {
		errs = append(errs, err)
	}
	if err := e.coord.Log().Close(); err != nil {
		errs = append(errs, err)
	}
	if err := e.lock.release(); err != nil {
		errs = append(errs, err)
	}
	return errors.Join(errs...)
}

func (e *Engine) rebuildIndexLocked() error {
	stored, err := e.store.ScanAll()
	if err != nil {
		return err
	}
	index := make(map[string][]Version)
	for _, item := range stored {
		record := item.Record
		var expiresAt time.Time
		if record.ExpiresAtUnixNano != 0 {
			expiresAt = time.Unix(0, record.ExpiresAtUnixNano)
		}
		version := Version{
			Version:           record.Version,
			Logical:           record.Logical,
			Key:               record.Key,
			Layer:             item.Layer,
			Value:             cloneBytes(record.Value),
			CreatedAt:         time.Unix(0, record.CreatedAtUnixNano),
			ExpiresAt:         expiresAt,
			ExpiresAtUnixNano: record.ExpiresAtUnixNano,
			Digest:            record.Digest,
		}
		index[record.Key] = append(index[record.Key], version)
	}
	for key := range index {
		sort.Slice(index[key], func(i, j int) bool {
			return index[key][i].Version < index[key][j].Version
		})
	}
	e.index = index
	return nil
}

func (e *Engine) syncManifestInventoryLocked() {
	e.manifest.Ensure()
	e.manifest.Layers = e.store.Layers()
	entries := make(map[string][]sweep.Ref, len(e.index))
	for key, versions := range e.index {
		refs := make([]sweep.Ref, 0, len(versions))
		for _, version := range versions {
			refs = append(refs, sweep.Ref{
				Key:               key,
				Version:           version.Version,
				Layer:             version.Layer,
				ExpiresAtUnixNano: version.ExpiresAtUnixNano,
				CreatedAtUnixNano: version.CreatedAt.UnixNano(),
				Logical:           version.Logical,
				Digest:            version.Digest,
			})
		}
		entries[key] = refs
	}
	e.manifest.Entries = entries
}

func (e *Engine) addFencesLocked(items []cleanuplog.Item, seq uint64) {
	for _, item := range items {
		if e.fences[item.Key] == nil {
			e.fences[item.Key] = map[uint64]uint64{}
		}
		e.fences[item.Key][item.Version] = seq
	}
}

func (e *Engine) removeVersionsLocked(items []cleanuplog.Item) {
	removed := make(map[string]map[uint64]struct{})
	for _, item := range items {
		if removed[item.Key] == nil {
			removed[item.Key] = map[uint64]struct{}{}
		}
		removed[item.Key][item.Version] = struct{}{}
	}
	for key, versions := range e.index {
		removedVersions := removed[key]
		if len(removedVersions) == 0 {
			continue
		}
		kept := make([]Version, 0, len(versions))
		for _, version := range versions {
			if _, ok := removedVersions[version.Version]; ok {
				continue
			}
			kept = append(kept, version)
		}
		if len(kept) == 0 {
			delete(e.index, key)
		} else {
			e.index[key] = kept
		}
	}
}

func cleanupItem(version Version) cleanuplog.Item {
	return cleanuplog.Item{
		Key:               version.Key,
		Version:           version.Version,
		Layer:             version.Layer,
		ExpiresAtUnixNano: version.ExpiresAtUnixNano,
		Digest:            version.Digest,
	}
}

func sortCleanupItems(items []cleanuplog.Item) {
	sort.Slice(items, func(i, j int) bool {
		if items[i].Key != items[j].Key {
			return items[i].Key < items[j].Key
		}
		return items[i].Version < items[j].Version
	})
}

func digestVersion(key string, version uint64, value []byte) string {
	hash := sha256.New()
	fmt.Fprintf(hash, "%s\x00%d\x00", key, version)
	_, _ = hash.Write(value)
	return hex.EncodeToString(hash.Sum(nil))
}

func cloneBytes(input []byte) []byte {
	if input == nil {
		return nil
	}
	output := make([]byte, len(input))
	copy(output, input)
	return output
}

func ensureDir(dir string) error { return osMkdirAll(dir, 0o755) }
