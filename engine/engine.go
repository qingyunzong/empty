// Package engine is a local single-machine sharded composite-update engine.
//
// It combines two independently usable packages:
//
//   - lock.Manager provides shared/exclusive shard locks with shared-to-
//     exclusive upgrade and immediate wait-for-graph cycle detection with
//     victim preemption;
//   - twopc.Coordinator provides durable per-branch prepare records plus a
//     commit/abort decision and restart recovery that redoes committed
//     transactions and sweeps unresolved prepared branches.
//
// A composite update reads its shard keys under shared locks, validates them,
// upgrades the shard locks to exclusive in request order, writes the 2PC
// prepare log, writes the commit decision (the atomic commit point), applies
// the mutations to the shard tables, and releases all locks. If the lock
// detector preempts the transaction the update returns lock.ErrDeadlock after
// rolling its locks back; UpdateWithRetry retries such attempts with fresh
// transaction ids.
package engine

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"runtime"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-db91cd2230/lock"
	"prescreen.local/ps-db91cd2230/twopc"
	"prescreen.local/ps-db91cd2230/wal"
)

// ErrInsufficientFunds is returned when a signed delta would make a value negative.
var ErrInsufficientFunds = errors.New("engine: insufficient balance for update")

// ErrClosed is returned after the engine has been closed.
var ErrClosed = errors.New("engine: engine closed")

// ErrEmptyRequest is returned for an update without branches.
var ErrEmptyRequest = errors.New("engine: update request has no branches")

// Op is one additive key mutation within a shard branch.
type Op struct {
	Key   string `json:"key"`
	Delta int64  `json:"delta"`
}

// EncodeOps serializes ops into the opaque branch payload.
func EncodeOps(ops []Op) ([]byte, error) {
	return json.Marshal(ops)
}

// DecodeOps deserializes a branch payload.
func DecodeOps(payload []byte) ([]Op, error) {
	var ops []Op
	if err := json.Unmarshal(payload, &ops); err != nil {
		return nil, fmt.Errorf("engine: decode ops: %w", err)
	}
	return ops, nil
}

// BranchRequest is one key mutation on one shard.
type BranchRequest struct {
	Shard lock.ShardID
	Key   string
	Delta int64
}

// Request is a cross-shard composite update. Branch order is the lock order
// used by the engine; callers may shuffle it to exercise arbitrary orders (the
// WFG detector is the safety net for cycles).
type Request struct {
	// ID optionally fixes the transaction id. When empty the engine generates
	// one. Retries always use a fresh suffixed id.
	ID       string
	Branches []BranchRequest
}

// UpdateReport describes a completed UpdateWithRetry call.
type UpdateReport struct {
	TxnID          string
	Attempts       int
	DeadlockAborts int
}

// Config holds engine construction options.
type Config struct {
	Dir         string
	Seed        map[lock.ShardID]map[string]int64
	WALSync     bool
	LockPolicy  lock.VictimPolicy
	EventBuffer int
	RandomSeed  int64
}

// Option configures an Engine.
type Option func(*Config)

// WithSeed provides initial shard values (baseline data outside the WAL).
func WithSeed(seed map[lock.ShardID]map[string]int64) Option {
	return func(c *Config) { c.Seed = seed }
}

// WithWALSync toggles fsync per WAL append (default true).
func WithWALSync(enabled bool) Option {
	return func(c *Config) { c.WALSync = enabled }
}

// WithLockPolicy sets the deadlock victim policy.
func WithLockPolicy(policy lock.VictimPolicy) Option {
	return func(c *Config) { c.LockPolicy = policy }
}

// WithLockEventBuffer sets the lock manager event ring buffer size.
func WithLockEventBuffer(n int) Option {
	return func(c *Config) { c.EventBuffer = n }
}

// Engine is a sharded composite-update engine.
type Engine struct {
	cfg    Config
	mgr    *lock.Manager
	coord  *twopc.Coordinator
	shards map[lock.ShardID]*Shard

	// applyMu guards shard map mutations and the applied-branch set. Runtime
	// mutations additionally hold the relevant shard exclusive locks.
	applyMu       sync.Mutex
	appliedBranch map[string]struct{}
	sweptTxn      map[string]struct{}

	idSeq  atomic.Uint64
	closed atomic.Bool

	lastRecovery *twopc.RecoverResult
}

// Shard is one partition's key-value table.
type Shard struct {
	ID   lock.ShardID
	data map[string]int64
}

// Open creates an engine rooted at dir, opens the WAL 2PC coordinator and runs
// restart recovery: committed transactions are redone onto the seed state and
// unresolved prepared branches are swept (abort decision appended).
func Open(dir string, opts ...Option) (*Engine, error) {
	cfg := Config{
		Dir:         dir,
		WALSync:     true,
		LockPolicy:  lock.VictimLeastWork,
		EventBuffer: 256,
		RandomSeed:  1,
	}
	for _, opt := range opts {
		opt(&cfg)
	}
	if cfg.Dir == "" {
		return nil, errors.New("engine: empty data directory")
	}

	mgr := lock.NewManager(
		lock.WithVictimPolicy(cfg.LockPolicy),
		lock.WithEventBuffer(cfg.EventBuffer),
		lock.WithRandomSeed(cfg.RandomSeed),
	)
	coord, err := twopc.Open(cfg.Dir, wal.WithSync(cfg.WALSync))
	if err != nil {
		return nil, err
	}

	e := &Engine{
		cfg:           cfg,
		mgr:           mgr,
		coord:         coord,
		shards:        make(map[lock.ShardID]*Shard),
		appliedBranch: make(map[string]struct{}),
		sweptTxn:      make(map[string]struct{}),
	}
	for sid, kv := range cfg.Seed {
		shard := &Shard{ID: sid, data: make(map[string]int64, len(kv))}
		for key, value := range kv {
			shard.data[key] = value
		}
		e.shards[sid] = shard
	}

	result, err := coord.RecoverWith(e)
	if err != nil {
		_ = coord.Close()
		return nil, fmt.Errorf("engine: recovery failed: %w", err)
	}
	e.lastRecovery = result
	return e, nil
}

// Manager exposes the underlying deadlock-aware lock manager.
func (e *Engine) Manager() *lock.Manager { return e.mgr }

// Coordinator exposes the underlying 2PC coordinator (e.g. to inject records
// in crash tests).
func (e *Engine) Coordinator() *twopc.Coordinator { return e.coord }

// LastRecovery returns the result of the recovery run at Open.
func (e *Engine) LastRecovery() *twopc.RecoverResult { return e.lastRecovery }

// Close closes the WAL. In-flight transactions must be finished first.
func (e *Engine) Close() error {
	if !e.closed.CompareAndSwap(false, true) {
		return nil
	}
	return e.coord.Close()
}

// Update executes one composite update attempt. It returns lock.ErrDeadlock
// (concretely *lock.DeadlockError) when the WFG detector preempts this
// transaction; in that case all locks held by the attempt have been released
// and no WAL decision was written.
func (e *Engine) Update(ctx context.Context, req Request) (string, error) {
	if e.closed.Load() {
		return "", ErrClosed
	}
	if len(req.Branches) == 0 {
		return "", ErrEmptyRequest
	}
	if ctx == nil {
		ctx = context.Background()
	}

	txnID := req.ID
	if txnID == "" {
		txnID = fmt.Sprintf("txn-%d-%d", time.Now().UnixNano(), e.idSeq.Add(1))
	}
	ltxn := lock.TxnID(txnID)

	// Group branch requests by shard while preserving first-seen order; that
	// order is the lock acquisition/upgrade order.
	shardOrder := make([]lock.ShardID, 0)
	byShard := make(map[lock.ShardID][]BranchRequest)
	for _, branch := range req.Branches {
		if _, ok := byShard[branch.Shard]; !ok {
			shardOrder = append(shardOrder, branch.Shard)
		}
		byShard[branch.Shard] = append(byShard[branch.Shard], branch)
	}

	rollbackLocks := func() {
		e.mgr.ReleaseAll(ltxn)
		e.mgr.Unregister(ltxn)
	}

	// Read phase: shared locks on every touched shard make the read values stable.
	for _, sid := range shardOrder {
		if err := e.mgr.AcquireShared(ctx, ltxn, sid); err != nil {
			rollbackLocks()
			return "", err
		}
	}

	// Read current values and validate the mutation (no negative balance).
	for _, sid := range shardOrder {
		shard := e.shardFor(sid)
		for _, branch := range byShard[sid] {
			current := shard.data[branch.Key]
			if current+branch.Delta < 0 {
				rollbackLocks()
				return "", fmt.Errorf("%w: shard=%s key=%s value=%d delta=%d",
					ErrInsufficientFunds, sid, branch.Key, current, branch.Delta)
			}
		}
	}

	// Upgrade phase: shared -> exclusive in request order. This is where
	// cross-shard upgrade cycles form and the WFG detector acts.
	for _, sid := range shardOrder {
		if err := e.mgr.AcquireExclusive(ctx, ltxn, sid); err != nil {
			rollbackLocks()
			return "", err
		}
	}

	// Prepare phase: one 2PC branch per shard with forward ops and inverse undo.
	branches := make([]twopc.Branch, 0, len(shardOrder))
	for _, sid := range shardOrder {
		ops := make([]Op, 0, len(byShard[sid]))
		undo := make([]Op, 0, len(byShard[sid]))
		for _, branch := range byShard[sid] {
			ops = append(ops, Op{Key: branch.Key, Delta: branch.Delta})
			undo = append(undo, Op{Key: branch.Key, Delta: -branch.Delta})
		}
		opsBytes, err := EncodeOps(ops)
		if err != nil {
			rollbackLocks()
			return "", err
		}
		undoBytes, err := EncodeOps(undo)
		if err != nil {
			rollbackLocks()
			return "", err
		}
		branches = append(branches, twopc.Branch{ID: string(sid), Ops: opsBytes, Undo: undoBytes})
	}

	txn := &twopc.Txn{ID: txnID, Branches: branches, CreatedAt: time.Now()}
	if err := e.coord.Prepare(txn); err != nil {
		_ = e.coord.Abort(txnID)
		rollbackLocks()
		return "", fmt.Errorf("prepare %s: %w", txnID, err)
	}

	// Commit point: the durable commit decision fixes the atomic outcome.
	if err := e.coord.Commit(txnID); err != nil {
		_ = e.coord.Abort(txnID)
		rollbackLocks()
		return "", fmt.Errorf("commit %s: %w", txnID, err)
	}

	// Apply after the commit decision is durable. All shard locks are held
	// exclusively, so other transactions cannot observe a partial application.
	e.applyCommitted(txnID, branches)
	rollbackLocks()
	return txnID, nil
}

// UpdateWithRetry runs Update, retrying deadlock preemptions with fresh
// transaction ids and a short bounded backoff. Business errors (for example
// ErrInsufficientFunds) and context errors are returned immediately.
func (e *Engine) UpdateWithRetry(ctx context.Context, req Request, maxAttempts int) (UpdateReport, error) {
	if maxAttempts <= 0 {
		maxAttempts = 128
	}
	if ctx == nil {
		ctx = context.Background()
	}

	baseID := req.ID
	deadlockAborts := 0
	var lastErr error
	for attempt := 1; attempt <= maxAttempts; attempt++ {
		attemptReq := req
		switch {
		case baseID == "":
			attemptReq.ID = "" // engine generates a unique id per attempt
		case attempt == 1:
			attemptReq.ID = baseID
		default:
			attemptReq.ID = fmt.Sprintf("%s-retry-%d", baseID, attempt)
		}

		reportTxnID, err := e.Update(ctx, attemptReq)
		if err == nil {
			return UpdateReport{TxnID: reportTxnID, Attempts: attempt, DeadlockAborts: deadlockAborts}, nil
		}
		lastErr = err
		if !errors.Is(err, lock.ErrDeadlock) {
			return UpdateReport{Attempts: attempt, DeadlockAborts: deadlockAborts}, err
		}
		deadlockAborts++

		// Yield so the victim's rollback and the winner's wake-up are scheduled
		// before retrying; the tiny bounded sleep reduces repeated collisions.
		runtime.Gosched()
		if backoff := time.Duration(attempt%8) * 100 * time.Microsecond; backoff > 0 {
			select {
			case <-time.After(backoff):
			case <-ctx.Done():
				return UpdateReport{Attempts: attempt, DeadlockAborts: deadlockAborts}, ctx.Err()
			}
		}
		if err := ctx.Err(); err != nil {
			return UpdateReport{Attempts: attempt, DeadlockAborts: deadlockAborts}, err
		}
	}
	return UpdateReport{Attempts: maxAttempts, DeadlockAborts: deadlockAborts},
		fmt.Errorf("engine: update gave up after %d attempts: %w", maxAttempts, lastErr)
}

// Balance returns the current value of one key under a shared lock.
func (e *Engine) Balance(ctx context.Context, sid lock.ShardID, key string) (int64, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	txn := lock.TxnID(fmt.Sprintf("read-%d", e.idSeq.Add(1)))
	if err := e.mgr.AcquireShared(ctx, txn, sid); err != nil {
		return 0, err
	}
	defer func() {
		e.mgr.ReleaseAll(txn)
		e.mgr.Unregister(txn)
	}()
	return e.shardFor(sid).data[key], nil
}
