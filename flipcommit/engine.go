package flipcommit

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"time"
)

// Engine is an opened flip-commit directory. All methods are safe for
// concurrent use; Merge calls are serialized so concurrent merges apply
// as a total order over the log.
type Engine struct {
	root    string
	cfg     Config
	buckets int
	faults  *FaultController

	mu       sync.Mutex
	lockFile *os.File
	logFile  *os.File

	closeOnce sync.Once

	commits []CommitRecord
	current *Manifest
	hist    *Histogram

	lastReport ReconcileReport
}

var txnSequence uint64

func newTxnID() string {
	var random [4]byte
	_, _ = rand.Read(random[:])
	return fmt.Sprintf("txn-%d-%06d-%s",
		time.Now().UnixNano(),
		atomic.AddUint64(&txnSequence, 1),
		hex.EncodeToString(random[:]))
}

// Open acquires the directory lock, initializes baseline state for a fresh
// root and runs full recovery/reconciliation before returning. The returned
// engine is ready to serve merges and reads.
func Open(root string, cfg Config) (*Engine, error) {
	if root == "" {
		return nil, errors.New("flipcommit: empty root path")
	}
	cfg = cfg.normalized()
	if err := ensureLayout(root); err != nil {
		return nil, err
	}
	lockFile, err := acquireLock(root)
	if err != nil {
		return nil, err
	}
	logFile, err := os.OpenFile(filepath.Join(root, fileLog),
		os.O_CREATE|os.O_RDWR|os.O_APPEND, 0o644)
	if err != nil {
		_ = lockFile.Close()
		return nil, err
	}
	e := &Engine{
		root:     root,
		cfg:      cfg,
		buckets:  cfg.BucketCount,
		faults:   cfg.Faults,
		lockFile: lockFile,
		logFile:  logFile,
	}
	if e.faults != nil {
		e.faults.CrashHook = e.abruptClose
	}

	if _, err := os.Stat(e.pointerPath()); err != nil {
		if !os.IsNotExist(err) {
			e.closeHandles()
			return nil, err
		}
		if err := e.writeBaseline(); err != nil {
			e.closeHandles()
			return nil, err
		}
	}
	if _, err := os.Stat(e.histPath()); err != nil {
		if !os.IsNotExist(err) {
			e.closeHandles()
			return nil, err
		}
		if err := atomicWriteJSON(e.histPath(),
			&Histogram{Version: 0, Buckets: make([]uint64, e.buckets)}); err != nil {
			e.closeHandles()
			return nil, err
		}
	}
	if _, err := e.recoverLocked(context.Background()); err != nil {
		e.closeHandles()
		return nil, err
	}
	return e, nil
}

// Close releases the log and flock handles. It is idempotent.
func (e *Engine) Close() error {
	e.mu.Lock()
	defer e.mu.Unlock()
	var closeErr error
	e.closeOnce.Do(func() {
		if e.logFile != nil {
			if err := e.logFile.Close(); closeErr == nil {
				closeErr = err
			}
		}
		if e.lockFile != nil {
			if err := e.lockFile.Close(); closeErr == nil {
				closeErr = err
			}
		}
	})
	return closeErr
}

// closeHandles tears down open file handles without synchronization. It is
// the in-process equivalent of process exit (which releases flock via the
// kernel) and is used by simulated-crash injection.
func (e *Engine) closeHandles() {
	e.closeOnce.Do(func() {
		if e.logFile != nil {
			_ = e.logFile.Close()
		}
		if e.lockFile != nil {
			_ = e.lockFile.Close()
		}
	})
}

func (e *Engine) abruptClose() { e.closeHandles() }

func (e *Engine) rootPath(parts ...string) string {
	return filepath.Join(append([]string{e.root}, parts...)...)
}

func (e *Engine) pointerPath() string {
	return e.rootPath(dirManifests, fileManifestPointer)
}

func (e *Engine) manifestPath(version uint64) string {
	return e.rootPath(dirManifests, fmt.Sprintf("%s%020d%s",
		manifestFilePrefix, version, manifestFileSuffix))
}

func (e *Engine) histPath() string {
	return e.rootPath(dirHist, fileHistPointer)
}

func (e *Engine) stagingDir(txnID string) string {
	return e.rootPath(dirStaging, "txn-"+txnID)
}

func (e *Engine) tableAbs(rootRelativePath string) string {
	return filepath.Join(e.root, filepath.FromSlash(rootRelativePath))
}

func (e *Engine) writeBaseline() error {
	baseline := Manifest{Version: 0, CreatedAt: time.Now().UTC(), Shards: []Shard{}}
	data, err := marshalIndent(baseline)
	if err != nil {
		return err
	}
	manifestPath := e.manifestPath(0)
	if err := atomicWriteFile(manifestPath, data, 0o644); err != nil {
		return err
	}
	sum := sha256.Sum256(data)
	pointer := Pointer{
		Version:  0,
		Manifest: relToRoot(e.root, manifestPath),
		SHA256:   hex.EncodeToString(sum[:]),
	}
	return atomicWriteJSON(e.pointerPath(), pointer)
}

// CurrentManifest returns a deep copy of the latest committed manifest.
func (e *Engine) CurrentManifest() Manifest {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.current == nil {
		return Manifest{Version: 0, Shards: []Shard{}}
	}
	return cloneManifest(*e.current)
}

// Histogram returns a deep copy of the reconciled histogram.
func (e *Engine) Histogram() Histogram {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.hist == nil {
		return Histogram{Version: 0, Buckets: make([]uint64, e.buckets)}
	}
	return cloneHistogram(*e.hist)
}

// LogRecords replays the flip log and returns all complete commit records.
func (e *Engine) LogRecords() ([]CommitRecord, error) {
	e.mu.Lock()
	defer e.mu.Unlock()
	records, _, err := scanLog(filepath.Join(e.root, fileLog))
	if err != nil {
		return nil, err
	}
	return records, nil
}

// LastReconcileReport returns the report from the most recent Open recovery
// or Reconcile call.
func (e *Engine) LastReconcileReport() ReconcileReport {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.lastReport
}

// Reconcile replays the log, completes committed-but-unpublished steps,
// reconciles the histogram against the manifest and runs orphan cleanup.
// It is idempotent and is also performed automatically by Open.
func (e *Engine) Reconcile(ctx context.Context) (ReconcileReport, error) {
	if err := ctx.Err(); err != nil {
		return ReconcileReport{}, err
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.recoverLocked(ctx)
}

// Cleanup runs only the orphan sweep.
func (e *Engine) Cleanup(ctx context.Context) (CleanupReport, error) {
	if err := ctx.Err(); err != nil {
		return CleanupReport{}, err
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.cleanupLocked()
}

// Verify checks histogram/manifest version equality, bucket-count equality
// against the manifest-derived distribution and presence of every shard
// file.
func (e *Engine) Verify(ctx context.Context) (VerifyReport, error) {
	if err := ctx.Err(); err != nil {
		return VerifyReport{}, err
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	report := VerifyReport{}
	if e.current == nil {
		return report, fmt.Errorf("%w: no committed manifest", ErrInconsistent)
	}
	report.ManifestVersion = e.current.Version
	histogram, err := e.loadHistogram()
	if err != nil {
		return report, err
	}
	report.HistogramVersion = histogram.Version
	expected, err := expectedHistogram(e.current, e.buckets)
	if err != nil {
		return report, err
	}
	report.Expected = expected
	report.Actual = cloneU64(histogram.Buckets)
	report.Drift = signedDiff(histogram.Buckets, expected)
	for _, shard := range e.current.Shards {
		if _, err := os.Stat(e.tableAbs(shard.Path)); err != nil {
			report.MissingFiles = append(report.MissingFiles, shard.Path)
		}
	}
	report.OK = histogram.Version == e.current.Version &&
		equalU64(histogram.Buckets, expected) &&
		len(report.MissingFiles) == 0
	return report, nil
}

// Merge executes one compaction transaction. Concurrent Merge calls are
// serialized by the engine mutex; each call observes the latest committed
// manifest and appends one flip record.
func (e *Engine) Merge(ctx context.Context, request MergeRequest) (*MergeResult, error) {
	if request.Build == nil {
		return nil, fmt.Errorf("%w: Build callback is required", ErrInvalidRequest)
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}

	e.mu.Lock()
	defer e.mu.Unlock()

	base := e.current
	if base == nil {
		return nil, fmt.Errorf("%w: engine has no manifest state", ErrInconsistent)
	}

	livePaths := make(map[string]bool, len(base.Shards))
	for _, shard := range base.Shards {
		livePaths[shard.Path] = true
	}
	retireSet := make(map[string]bool, len(request.Retire))
	for _, path := range request.Retire {
		if !livePaths[path] {
			return nil, fmt.Errorf("%w: retire path %q is not in manifest version %d",
				ErrInvalidRequest, path, base.Version)
		}
		if retireSet[path] {
			return nil, fmt.Errorf("%w: duplicate retire path %q", ErrInvalidRequest, path)
		}
		retireSet[path] = true
	}

	txnID := newTxnID()
	staging := e.stagingDir(txnID)
	if err := os.MkdirAll(staging, 0o755); err != nil {
		return nil, err
	}
	if err := e.faults.Cut(CutTxnBegin); err != nil {
		if !isCrashError(err) {
			_ = os.RemoveAll(staging)
		}
		return nil, err
	}

	if err := e.faults.Cut(CutBuildStart); err != nil {
		if !isCrashError(err) {
			_ = os.RemoveAll(staging)
		}
		return nil, err
	}
	specs, buildErr := request.Build(staging)
	if buildErr != nil {
		if isCrashError(buildErr) {
			return nil, buildErr
		}
		_ = os.RemoveAll(staging)
		return nil, fmt.Errorf("build new shards: %w", buildErr)
	}
	if err := e.faults.Cut(CutBuildDone); err != nil {
		if !isCrashError(err) {
			_ = os.RemoveAll(staging)
		}
		return nil, err
	}
	if len(specs) == 0 {
		_ = os.RemoveAll(staging)
		return nil, fmt.Errorf("%w: Build returned no shards", ErrInvalidRequest)
	}

	// Assemble the new full manifest while publishing artifacts.
	newManifest := Manifest{
		Version:   base.Version + 1,
		CreatedAt: time.Now().UTC(),
		Shards:    make([]Shard, 0, len(base.Shards)+len(specs)),
	}
	for _, shard := range base.Shards {
		if len(shard.Counts) != e.buckets {
			return nil, fmt.Errorf("%w: existing shard %q has %d counts, expected %d",
				ErrInconsistent, shard.Name, len(shard.Counts), e.buckets)
		}
		if !retireSet[shard.Path] {
			newManifest.Shards = append(newManifest.Shards, shard)
		}
	}

	nameSet := make(map[string]bool, len(specs))
	published := make([]Shard, 0, len(specs))
	for _, spec := range specs {
		if err := validateShardSpec(spec, e.buckets); err != nil {
			e.rollbackPublished(published, staging)
			return nil, err
		}
		if nameSet[spec.Name] {
			err := fmt.Errorf("%w: duplicate shard name %q", ErrInvalidRequest, spec.Name)
			e.rollbackPublished(published, staging)
			return nil, err
		}
		nameSet[spec.Name] = true

		src := filepath.Join(staging, filepath.Base(spec.File))
		digest, size, err := hashFile(src)
		if err != nil {
			e.rollbackPublished(published, staging)
			return nil, fmt.Errorf("hash staged shard %q: %w", spec.Name, err)
		}
		finalRel := filepath.ToSlash(filepath.Join(dirTables, spec.Name))
		dst := e.tableAbs(finalRel)
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			e.rollbackPublished(published, staging)
			return nil, err
		}
		if _, err := os.Stat(dst); err == nil {
			err := fmt.Errorf("%w: shard path %s already exists", ErrInvalidRequest, finalRel)
			e.rollbackPublished(published, staging)
			return nil, err
		} else if !os.IsNotExist(err) {
			e.rollbackPublished(published, staging)
			return nil, err
		}
		if err := os.Rename(src, dst); err != nil {
			e.rollbackPublished(published, staging)
			return nil, fmt.Errorf("publish shard %q: %w", spec.Name, err)
		}
		published = append(published, Shard{
			Name:   spec.Name,
			Path:   finalRel,
			MinKey: hex.EncodeToString(spec.MinKey),
			MaxKey: hex.EncodeToString(spec.MaxKey),
			Size:   size,
			SHA256: digest,
			Counts: cloneU64(spec.Counts),
		})
		newManifest.Shards = append(newManifest.Shards, published[len(published)-1])

		if err := e.faults.Cut(CutArtifactPublish); err != nil {
			if isCrashError(err) {
				return nil, err
			}
			e.rollbackPublished(published, staging)
			return nil, err
		}
	}
	if err := syncDir(e.rootPath(dirTables)); err != nil {
		e.rollbackPublished(published, staging)
		return nil, err
	}

	oldTotal, err := expectedHistogram(base, e.buckets)
	if err != nil {
		e.rollbackPublished(published, staging)
		return nil, err
	}
	newTotal, err := expectedHistogram(&newManifest, e.buckets)
	if err != nil {
		e.rollbackPublished(published, staging)
		return nil, err
	}
	record := &CommitRecord{
		Kind:        "flip-commit",
		TxnID:       txnID,
		Version:     newManifest.Version,
		CommittedAt: time.Now().UTC(),
		Manifest:    newManifest,
		HistDelta:   signedDiff(newTotal, oldTotal),
		HistAfter:   cloneU64(newTotal),
		Retire:      cloneStrings(request.Retire),
	}

	durable, appendErr := e.appendCommit(record)
	if appendErr != nil {
		if isCrashError(appendErr) {
			return nil, appendErr
		}
		if !durable {
			e.rollbackPublished(published, staging)
			return nil, appendErr
		}
		// The commit record is durable; only a post-commit cut failed.
		// Record the committed state in memory and let Reconcile finish.
		e.noteCommitted(record)
		return nil, appendErr
	}
	e.noteCommitted(record)

	if err := e.flipPointerLocked(*record); err != nil {
		return nil, err
	}
	if _, err := e.advanceHistogramLocked(e.commits); err != nil {
		return nil, err
	}
	if err := e.retireLocked(*record); err != nil {
		return nil, err
	}
	if _, err := e.cleanupLocked(); err != nil {
		return nil, err
	}

	histogram := e.hist
	if histogram == nil {
		histogram = &Histogram{Version: record.Version, Buckets: cloneU64(record.HistAfter)}
	}
	return &MergeResult{
		TxnID:     record.TxnID,
		Version:   record.Version,
		Manifest:  cloneManifest(record.Manifest),
		Histogram: cloneHistogram(*histogram),
	}, nil
}

func validateShardSpec(spec ShardSpec, buckets int) error {
	if spec.Name == "" {
		return fmt.Errorf("%w: shard name is empty", ErrInvalidRequest)
	}
	if filepath.Base(spec.Name) != spec.Name || filepath.IsAbs(spec.Name) {
		return fmt.Errorf("%w: shard name %q must be a plain file name", ErrInvalidRequest, spec.Name)
	}
	if spec.File == "" || filepath.Base(spec.File) != spec.File || filepath.IsAbs(spec.File) {
		return fmt.Errorf("%w: shard file %q must be a basename inside staging", ErrInvalidRequest, spec.File)
	}
	if len(spec.Counts) != buckets {
		return fmt.Errorf("%w: shard %q counts length %d != bucket count %d",
			ErrInvalidRequest, spec.Name, len(spec.Counts), buckets)
	}
	return nil
}

func (e *Engine) rollbackPublished(published []Shard, staging string) {
	for _, shard := range published {
		_ = os.Remove(e.tableAbs(shard.Path))
	}
	_ = os.RemoveAll(staging)
}

func (e *Engine) noteCommitted(record *CommitRecord) {
	e.commits = append(e.commits, *record)
	manifest := record.Manifest
	e.current = &manifest
}

func cloneStrings(in []string) []string {
	if in == nil {
		return nil
	}
	out := make([]string, len(in))
	copy(out, in)
	return out
}

func isCrashError(err error) bool {
	return errors.Is(err, ErrSimulatedCrash)
}
