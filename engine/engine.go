// Package engine composes the persistent sliding dedup table, the framed WAL
// and the zero-lock group-commit barrier into an exactly-once commit service.
//
// Commit(requestID, payload) guarantees that a given request ID is durably
// committed at most once:
//
//   - A hit in the rebuilt sliding table returns the original receipt with
//     no new log write (idempotent retry fast path).
//   - Concurrent callers carrying the same ID are coalesced by an in-flight
//     flight; only one pipeline appends the record.
//   - The append is group-committed: many requests share one write + fsync,
//     and the barrier wakes all waiters only after durability.
//   - On Open, an atomic snapshot is loaded and only the WAL tail is replayed
//     to rebuild the index; a torn tail is truncated before serving. Replay
//     never touches the commit wake path.
package engine

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-4f67a2d7ad/dedup"
	"prescreen.local/ps-4f67a2d7ad/wal"
)

// ErrClosed is returned by Commit after the engine has been closed.
var ErrClosed = errors.New("engine: closed")

// Materializer applies a durably committed record to the derived local state.
// Implementations must be deterministic because Open replays every record to
// rebuild the materialized view.
type Materializer interface {
	Apply(rec wal.Record) error
}

// CommitResult is the durable receipt returned to callers. The same request
// ID always yields the same Seq/Offset, including after restart.
type CommitResult struct {
	ID     string `json:"id"`
	Seq    uint64 `json:"seq"`
	Offset int64  `json:"offset"`
}

func (r *CommitResult) encodeReceipt() []byte {
	b, err := json.Marshal(r)
	if err != nil {
		// All fields are JSON-safe scalar types.
		panic(fmt.Sprintf("engine: encode receipt: %v", err))
	}
	return b
}

func decodeReceipt(b []byte) (*CommitResult, error) {
	var r CommitResult
	if err := json.Unmarshal(b, &r); err != nil {
		return nil, err
	}
	return &r, nil
}

// RebuildInfo describes the fast index rebuild performed by Open.
type RebuildInfo struct {
	SnapshotLoaded   bool
	SnapshotCorrupt  bool
	SnapshotEntries  int
	SnapshotSeq      uint64
	TailRecords      int
	TornTailDetected bool
	TornTailBytes    int64
	RestoredEntries  int
	ReplayedRecords  int
	Elapsed          time.Duration
}

// Stats is an operational snapshot of the engine.
type Stats struct {
	WindowEntries   int
	LiveCommits     uint64
	RestoredRecords int
	MaterializeErrs uint64
	Batch           wal.Stats
	Rebuild         RebuildInfo
}

// Options configures an Engine.
type Options struct {
	// Dir is the directory holding wal.log and dedup.snapshot. Required.
	Dir string
	// TableSize is the sliding dedup window capacity (default 100_000).
	// It must cover the upstream retry horizon so late retries stay deduped.
	TableSize int
	// TableTTL optionally bounds the window by age. Zero disables.
	TableTTL time.Duration
	// SnapshotEvery writes an atomic snapshot after every N live commits.
	// Zero disables periodic snapshots (a snapshot is still written on Close
	// unless SkipSnapshotOnClose is true).
	SnapshotEvery int
	// SkipSnapshotOnClose disables the final atomic snapshot written by Close.
	// The final snapshot is on by default so a restart loads the window fast.
	SkipSnapshotOnClose bool

	// Batch tuning for the group-commit barrier.
	BatchMax    int
	BatchBytes  int
	BatchLinger time.Duration
	QueueSize   int

	// Materializer optionally rebuilds/updates derived state.
	Materializer Materializer
	// Now injects the clock.
	Now func() time.Time
	// WALOpenFile overrides WAL file opening (fault injection).
	WALOpenFile func(path string) (wal.File, error)
	// MaxFrameBytes passes through to the WAL decoder.
	MaxFrameBytes int
}

// Engine is the importable exactly-once commit service.
type Engine struct {
	dir         string
	walPath     string
	snapPath    string
	table       *dedup.SlidingTable
	log         *wal.Log
	batch       *wal.GroupCommit
	mat         Materializer
	now         func() time.Time
	snapEvery   uint64
	snapOnClose bool

	inflight  sync.Map // request ID -> *flight
	pipeWg    sync.WaitGroup
	closed    atomic.Bool
	closeOnce sync.Once

	liveCommits     atomic.Uint64
	materializeErrs atomic.Uint64
	restoredRecords int
	rebuild         RebuildInfo
}

type flight struct {
	done chan struct{}
	res  *CommitResult
	err  error
}

// Open creates or reopens the engine in opts.Dir and performs the fast index
// rebuild before the group-commit path starts serving.
func Open(ctx context.Context, opts Options) (*Engine, error) {
	if opts.Dir == "" {
		return nil, errors.New("engine: Options.Dir is required")
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	start := time.Now()
	if err := os.MkdirAll(opts.Dir, 0o755); err != nil {
		return nil, fmt.Errorf("engine: create dir: %w", err)
	}
	now := opts.Now
	if now == nil {
		now = time.Now
	}
	tableSize := opts.TableSize
	if tableSize <= 0 {
		tableSize = 100_000
	}
	snapOnClose := !opts.SkipSnapshotOnClose

	walPath := filepath.Join(opts.Dir, "wal.log")
	snapPath := filepath.Join(opts.Dir, "dedup.snapshot")

	lg, err := wal.Open(wal.Options{
		Path:          walPath,
		OpenFile:      opts.WALOpenFile,
		MaxFrameBytes: opts.MaxFrameBytes,
	})
	if err != nil {
		return nil, fmt.Errorf("engine: open wal: %w", err)
	}

	table := dedup.New(dedup.Options{
		MaxEntries: tableSize,
		TTL:        opts.TableTTL,
		Now:        now,
	})
	info := RebuildInfo{}

	snap, snapErr := dedup.LoadSnapshot(snapPath)
	switch {
	case snapErr == nil && snap != nil:
		table.Restore(snap)
		info.SnapshotLoaded = true
		info.SnapshotEntries = len(snap.Entries)
		info.SnapshotSeq = snap.LastSeq
	case errors.Is(snapErr, dedup.ErrSnapshotCorrupt):
		// Atomic rename means a live snapshot is either complete or absent;
		// a corrupt one is unexpected (external damage). Fall back to a
		// full WAL scan instead of losing dedup memory.
		info.SnapshotCorrupt = true
	default:
		if snapErr != nil {
			_ = lg.Close()
			return nil, fmt.Errorf("engine: load snapshot: %w", snapErr)
		}
	}

	// Scan the valid WAL prefix once. The dedup index rebuilds fast from the
	// snapshot plus only the frames past its checkpoint; the deterministic
	// materialized view is rebuilt by applying every valid frame.
	full, err := lg.Replay()
	if err != nil {
		_ = lg.Close()
		return nil, fmt.Errorf("engine: replay wal: %w", err)
	}
	if full.Torn || full.ValidEnd < full.Size {
		info.TornTailDetected = true
		info.TornTailBytes = full.Size - full.ValidEnd
		if err := lg.Truncate(full.ValidEnd); err != nil {
			_ = lg.Close()
			return nil, fmt.Errorf("engine: truncate torn tail: %w", err)
		}
	}

	maxSeq := info.SnapshotSeq
	from := int64(0)
	if info.SnapshotLoaded {
		from = snap.EndOffset
	}
	tailRecords := 0
	for i := range full.Records {
		rec := full.Records[i]
		if rec.Seq > maxSeq {
			maxSeq = rec.Seq
		}
		if opts.Materializer != nil {
			if err := opts.Materializer.Apply(rec); err != nil {
				_ = lg.Close()
				return nil, fmt.Errorf("engine: replay materialize %q: %w", rec.ID, err)
			}
		}
		// Snapshot already restores window entries up to its checkpoint;
		// admit only frames strictly after that boundary.
		if rec.Offset < from {
			continue
		}
		receipt := (&CommitResult{ID: rec.ID, Seq: rec.Seq, Offset: rec.Offset}).encodeReceipt()
		table.Admit(dedup.Entry{
			ID:        rec.ID,
			Seq:       rec.Seq,
			Offset:    rec.Offset,
			EndOffset: rec.EndOffset,
			At:        time.Unix(0, rec.Ts),
			Receipt:   receipt,
		})
		tailRecords++
	}
	lg.SetNextSeq(maxSeq)

	info.RestoredEntries = table.Len()
	info.TailRecords = tailRecords
	info.ReplayedRecords = len(full.Records)
	info.Elapsed = time.Since(start)

	batch := wal.NewGroupCommit(lg, wal.BatchConfig{
		MaxBatch:  opts.BatchMax,
		MaxBytes:  opts.BatchBytes,
		MaxLinger: opts.BatchLinger,
		QueueSize: opts.QueueSize,
	})

	e := &Engine{
		dir:             opts.Dir,
		walPath:         walPath,
		snapPath:        snapPath,
		table:           table,
		log:             lg,
		batch:           batch,
		mat:             opts.Materializer,
		now:             now,
		snapEvery:       uint64(opts.SnapshotEvery),
		snapOnClose:     snapOnClose,
		restoredRecords: info.ReplayedRecords,
		rebuild:         info,
	}
	return e, nil
}

// Commit submits a write request identified by id with opaque payload.
//
// It returns the durable receipt for the first commit of id. Every retry
// (concurrent or after restart) returns the same receipt and never appends a
// second record or re-runs the live materialization.
func (e *Engine) Commit(ctx context.Context, id string, payload []byte) (*CommitResult, error) {
	if id == "" {
		return nil, errors.New("engine: empty request id")
	}
	if e.closed.Load() {
		return nil, ErrClosed
	}

	// Fast durable dedup path: the window was rebuilt from snapshot+WAL.
	if entry, ok := e.table.Lookup(id); ok {
		res, err := decodeReceipt(entry.Receipt)
		if err != nil {
			return nil, fmt.Errorf("engine: decode stored receipt for %q: %w", id, err)
		}
		return res, nil
	}

	// Coalesce concurrent first attempts for the same ID into one pipeline.
	f := &flight{done: make(chan struct{})}
	actual, loaded := e.inflight.LoadOrStore(id, f)
	if loaded {
		return e.waitFlight(ctx, actual.(*flight))
	}

	e.pipeWg.Add(1)
	go e.commitPipeline(id, payload, f)
	return e.waitFlight(ctx, f)
}

func (e *Engine) waitFlight(ctx context.Context, f *flight) (*CommitResult, error) {
	select {
	case <-f.done:
		if f.err != nil {
			return nil, f.err
		}
		return f.res, nil
	case <-ctx.Done():
		// The owning pipeline keeps running and will finish the commit; the
		// caller's timeout only makes this attempt stop waiting. A retry
		// coalesces onto the same flight or the rebuilt table entry.
		return nil, ctx.Err()
	}
}

// commitPipeline is the single owner of the append for one request ID.
func (e *Engine) commitPipeline(id string, payload []byte, f *flight) {
	defer e.pipeWg.Done()
	defer e.inflight.Delete(id)
	defer close(f.done)

	// Re-check the table in case the ID was admitted through another path.
	if entry, ok := e.table.Lookup(id); ok {
		if res, err := decodeReceipt(entry.Receipt); err == nil {
			f.res = res
			return
		}
	}

	ts := e.now().UnixNano()
	ticket, err := e.batch.Submit(context.Background(), wal.Record{
		Type:    wal.TypeCommit,
		ID:      id,
		Payload: append([]byte(nil), payload...),
		Ts:      ts,
	})
	if err != nil {
		f.err = err
		return
	}
	appended, err := ticket.Wait()
	if err != nil {
		f.err = fmt.Errorf("engine: group commit %q: %w", id, err)
		return
	}

	rec := wal.Record{
		Seq:       appended.Seq,
		Type:      wal.TypeCommit,
		ID:        id,
		Payload:   payload,
		Ts:        ts,
		Offset:    appended.Offset,
		EndOffset: appended.EndOffset,
	}
	res := &CommitResult{ID: id, Seq: appended.Seq, Offset: appended.Offset}

	// Admit the durable commit into the dedup window before touching the
	// derived view: uniqueness is anchored by the WAL record + index.
	e.table.Admit(dedup.Entry{
		ID:        id,
		Seq:       appended.Seq,
		Offset:    appended.Offset,
		EndOffset: appended.EndOffset,
		At:        e.now(),
		Receipt:   res.encodeReceipt(),
	})
	e.liveCommits.Add(1)

	if e.mat != nil {
		if err := e.mat.Apply(rec); err != nil {
			e.materializeErrs.Add(1)
			// The commit is durable and deduped; the derived view is
			// reconciled by replay on next Open. Surface the counter in
			// Stats rather than duplicating the request.
			_ = err
		}
	}

	if e.snapEvery > 0 {
		n := e.liveCommits.Load()
		if n%e.snapEvery == 0 {
			if err := e.saveSnapshot(); err != nil {
				// Snapshot is an optimization; WAL replay remains correct.
				_ = err
			}
		}
	}
	f.res = res
}

// RebuildInfo returns the rebuild statistics from Open.
func (e *Engine) RebuildInfo() RebuildInfo { return e.rebuild }

// Stats returns current counters.
func (e *Engine) Stats() Stats {
	return Stats{
		WindowEntries:   e.table.Len(),
		LiveCommits:     e.liveCommits.Load(),
		RestoredRecords: e.restoredRecords,
		MaterializeErrs: e.materializeErrs.Load(),
		Batch:           e.batch.Metrics().Snapshot(),
		Rebuild:         e.rebuild,
	}
}

// SaveSnapshot forces an atomic snapshot of the current window.
func (e *Engine) SaveSnapshot() error { return e.saveSnapshot() }

func (e *Engine) saveSnapshot() error {
	snap := e.table.Snapshot()
	return dedup.SaveSnapshot(e.snapPath, snap)
}

// Flush waits for all submitted batches to be durable.
func (e *Engine) Flush(ctx context.Context) error {
	return e.batch.Flush(ctx)
}

// Close quiesces pipelines, writes the final snapshot (unless disabled),
// drains the group committer and closes the WAL. It is safe to call once.
func (e *Engine) Close() error {
	var firstErr error
	e.closeOnce.Do(func() {
		e.closed.Store(true)
		// Wait for every owner pipeline to finish its durable append and
		// index admission before checkpointing/shutting down.
		e.pipeWg.Wait()
		if e.snapOnClose {
			if err := e.saveSnapshot(); err != nil && firstErr == nil {
				firstErr = fmt.Errorf("engine: final snapshot: %w", err)
			}
		}
		if err := e.batch.Close(context.Background()); err != nil && firstErr == nil {
			firstErr = fmt.Errorf("engine: barrier close: %w", err)
		}
		if err := e.log.Close(); err != nil && firstErr == nil {
			firstErr = fmt.Errorf("engine: wal close: %w", err)
		}
	})
	return firstErr
}

// WALPath returns the WAL file path (for independent verification scans).
func (e *Engine) WALPath() string { return e.walPath }

// SnapshotPath returns the snapshot file path.
func (e *Engine) SnapshotPath() string { return e.snapPath }

// VerifyWAL scans the WAL independently and returns one record per frame.
func (e *Engine) VerifyWAL() ([]wal.Record, error) {
	return wal.ScanFile(e.walPath)
}
