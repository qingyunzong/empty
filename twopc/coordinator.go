// Package twopc provides a local write-ahead two-phase commit coordinator
// with restart recovery and unresolved-branch sweeping.
//
// Protocol for a cross-shard composite transaction:
//
//  1. Prepare: for every participant branch (one per shard) the coordinator
//     appends a durable KindPrepare record carrying the branch operations and
//     their compensation/undo image, and fsyncs it. Phase 1 is complete only
//     after every branch record is durable.
//  2. Commit: the coordinator appends one durable KindCommit decision. This is
//     the atomic commit point; after it returns the caller may apply the
//     branch effects to the live shards (or they are redone on recovery).
//  3. Abort: a KindAbort decision closes a failed/rolled-back transaction.
//
// On restart Recover replays the log. Transactions with a commit decision are
// returned for redo; transactions with an abort decision are discarded;
// transactions stuck in the prepared state (crash between prepare and the
// decision) are the "unresolved branches" and are immediately swept: the
// coordinator appends a durable abort decision and returns them so callers can
// run compensation. The sweep is idempotent because the appended abort records
// are replayed on the next recovery.
package twopc

import (
	"encoding/binary"
	"errors"
	"fmt"
	"sort"
	"sync"
	"time"

	"prescreen.local/ps-db91cd2230/wal"
)

// ErrAlreadyCommitted is returned when Abort is called for a committed txn.
var ErrAlreadyCommitted = errors.New("twopc: transaction already committed")

// Phase is the recovered lifecycle state of a transaction.
type Phase string

const (
	PhasePrepared  Phase = "prepared"
	PhaseCommitted Phase = "committed"
	PhaseAborted   Phase = "aborted"
)

// Branch is one participant (shard) of a composite transaction. Ops is the
// opaque forward mutation encoded by the caller; Undo is the compensation
// payload (inverse mutation or before-image) used when a prepared branch is
// swept.
type Branch struct {
	ID   string
	Ops  []byte
	Undo []byte
}

// Txn is a composite transaction with its ordered branches.
type Txn struct {
	ID        string
	Branches  []Branch
	CreatedAt time.Time
}

// RecoverResult is the outcome of restart recovery.
type RecoverResult struct {
	// Committed contains transactions with a durable commit decision, in
	// first-seen log order. Their branches must be redone.
	Committed []*Txn
	// Swept contains previously in-doubt prepared transactions; recovery has
	// appended an abort decision for each and their branches should be
	// compensated/rolled back.
	Swept []*Txn
	// Aborted contains transactions that already had an abort decision.
	Aborted []*Txn
}

// BranchExecutor applies commit redo and sweep compensation for branches.
// Implementations must be idempotent per (txn, branch) because recovery may be
// retried.
type BranchExecutor interface {
	RedoCommit(txnID string, branch Branch) error
	UndoSweep(txnID string, branch Branch) error
}

// Coordinator coordinates 2PC over a wal.Log.
type Coordinator struct {
	log   *wal.Log
	mu    sync.Mutex
	txns  map[string]*Txn
	phase map[string]Phase
	order []string
}

// New wraps an existing WAL log as a coordinator.
func New(log *wal.Log) *Coordinator {
	return &Coordinator{
		log:   log,
		txns:  make(map[string]*Txn),
		phase: make(map[string]Phase),
	}
}

// Open opens (or creates) the WAL directory and returns a coordinator. It does
// not run recovery; call Recover or RecoverWith after wiring participants.
func Open(dir string, opts ...wal.Option) (*Coordinator, error) {
	log, err := wal.Open(dir, opts...)
	if err != nil {
		return nil, err
	}
	return New(log), nil
}

// WAL exposes the underlying log (for diagnostics or low-level reads).
func (c *Coordinator) WAL() *wal.Log { return c.log }

// Close closes the underlying WAL.
func (c *Coordinator) Close() error { return c.log.Close() }

// Prepare durably writes one prepare record per branch. After Prepare returns
// nil all branch records are fsynced and the transaction is in PhasePrepared.
func (c *Coordinator) Prepare(txn *Txn) error {
	if txn == nil || txn.ID == "" {
		return errors.New("twopc: prepare requires a non-empty txn id")
	}
	if len(txn.Branches) == 0 {
		return fmt.Errorf("twopc: txn %s has no branches", txn.ID)
	}

	c.mu.Lock()
	defer c.mu.Unlock()
	if phase, exists := c.phase[txn.ID]; exists {
		return fmt.Errorf("twopc: txn %s already in phase %s", txn.ID, phase)
	}

	now := time.Now().UnixNano()
	for i, branch := range txn.Branches {
		payload := encodeBranchPrepare(txn.ID, uint32(i), uint32(len(txn.Branches)), branch)
		rec := wal.Record{
			Kind:      wal.KindPrepare,
			TxnID:     txn.ID,
			Timestamp: now,
			Payload:   payload,
		}
		if err := c.log.Append(rec); err != nil {
			return fmt.Errorf("twopc: prepare branch %d/%d of %s: %w", i, len(txn.Branches), txn.ID, err)
		}
	}
	c.txns[txn.ID] = cloneTxn(txn)
	c.phase[txn.ID] = PhasePrepared
	c.order = append(c.order, txn.ID)
	return nil
}

// Commit writes the durable commit decision. This is the atomic commit point:
// once it returns nil the transaction must survive any crash via redo.
func (c *Coordinator) Commit(txnID string) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.phase[txnID] != PhasePrepared {
		return fmt.Errorf("twopc: commit requires prepared txn %s (current phase %q)", txnID, c.phase[txnID])
	}
	if err := c.log.Append(wal.Record{
		Kind:      wal.KindCommit,
		TxnID:     txnID,
		Timestamp: time.Now().UnixNano(),
	}); err != nil {
		return fmt.Errorf("twopc: commit %s: %w", txnID, err)
	}
	c.phase[txnID] = PhaseCommitted
	return nil
}

// Abort writes a durable abort decision. Aborting an already-aborted txn is
// idempotent; aborting a committed txn returns ErrAlreadyCommitted.
func (c *Coordinator) Abort(txnID string) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	switch c.phase[txnID] {
	case PhaseCommitted:
		return ErrAlreadyCommitted
	case PhaseAborted:
		return nil
	}
	if err := c.log.Append(wal.Record{
		Kind:      wal.KindAbort,
		TxnID:     txnID,
		Timestamp: time.Now().UnixNano(),
	}); err != nil {
		return fmt.Errorf("twopc: abort %s: %w", txnID, err)
	}
	if _, ok := c.txns[txnID]; !ok {
		c.txns[txnID] = &Txn{ID: txnID}
	}
	c.phase[txnID] = PhaseAborted
	if !contains(c.order, txnID) {
		c.order = append(c.order, txnID)
	}
	return nil
}

// PhaseOf returns the cached lifecycle phase of a txn in this coordinator.
func (c *Coordinator) PhaseOf(txnID string) (Phase, bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	phase, ok := c.phase[txnID]
	return phase, ok
}

// Recover replays the WAL and sweeps every in-doubt prepared transaction by
// appending an abort decision. It returns the classified transactions.
func (c *Coordinator) Recover() (*RecoverResult, error) {
	records, err := c.log.ReadAll()
	if err != nil {
		return nil, err
	}
	return c.replay(records)
}

// RecoverWith runs Recover and then drives the executor: committed branches are
// redone in log order and swept branches are compensated. Executor callbacks
// run after the replay lock is released so participants may call back into the
// coordinator without lock-order issues.
func (c *Coordinator) RecoverWith(executor BranchExecutor) (*RecoverResult, error) {
	result, err := c.Recover()
	if err != nil || executor == nil {
		return result, err
	}
	for _, txn := range result.Committed {
		for _, branch := range txn.Branches {
			if err := executor.RedoCommit(txn.ID, branch); err != nil {
				return result, fmt.Errorf("twopc: redo %s branch %s: %w", txn.ID, branch.ID, err)
			}
		}
	}
	for _, txn := range result.Swept {
		for _, branch := range txn.Branches {
			if err := executor.UndoSweep(txn.ID, branch); err != nil {
				return result, fmt.Errorf("twopc: sweep undo %s branch %s: %w", txn.ID, branch.ID, err)
			}
		}
	}
	return result, nil
}

func (c *Coordinator) replay(records []wal.Record) (*RecoverResult, error) {
	c.mu.Lock()
	defer c.mu.Unlock()

	c.txns = make(map[string]*Txn)
	c.phase = make(map[string]Phase)
	c.order = nil

	branches := make(map[string]map[uint32]Branch)

	for _, rec := range records {
		switch rec.Kind {
		case wal.KindPrepare:
			wire, err := decodeBranchPrepare(rec.Payload)
			if err != nil {
				return nil, fmt.Errorf("replay prepare record: %w", err)
			}
			if _, ok := c.txns[wire.TxnID]; !ok {
				c.txns[wire.TxnID] = &Txn{ID: wire.TxnID, CreatedAt: time.Unix(0, rec.Timestamp)}
				branches[wire.TxnID] = make(map[uint32]Branch)
				c.order = append(c.order, wire.TxnID)
			}
			branches[wire.TxnID][wire.Index] = Branch{
				ID:   wire.BranchID,
				Ops:  append([]byte(nil), wire.Ops...),
				Undo: append([]byte(nil), wire.Undo...),
			}
			// A prepare record also establishes prepared state unless a later
			// decision record overrides it while replaying in order.
			if c.phase[wire.TxnID] == "" {
				c.phase[wire.TxnID] = PhasePrepared
			}
		case wal.KindCommit:
			c.phase[rec.TxnID] = PhaseCommitted
			if _, ok := c.txns[rec.TxnID]; !ok {
				c.txns[rec.TxnID] = &Txn{ID: rec.TxnID}
				c.order = append(c.order, rec.TxnID)
			}
		case wal.KindAbort:
			c.phase[rec.TxnID] = PhaseAborted
			if _, ok := c.txns[rec.TxnID]; !ok {
				c.txns[rec.TxnID] = &Txn{ID: rec.TxnID}
				c.order = append(c.order, rec.TxnID)
			}
		}
	}

	result := &RecoverResult{}
	for _, id := range c.order {
		txn := c.txns[id]
		if byIndex := branches[id]; len(byIndex) > 0 {
			indices := make([]uint32, 0, len(byIndex))
			for idx := range byIndex {
				indices = append(indices, idx)
			}
			sort.Slice(indices, func(i, j int) bool { return indices[i] < indices[j] })
			txn.Branches = make([]Branch, 0, len(indices))
			for _, idx := range indices {
				txn.Branches = append(txn.Branches, byIndex[idx])
			}
		}

		switch c.phase[id] {
		case PhaseCommitted:
			result.Committed = append(result.Committed, txn)
		case PhaseAborted:
			result.Aborted = append(result.Aborted, txn)
		default:
			// Unresolved prepared branch set: the commit decision never became
			// durable. Sweep it with a durable abort decision.
			if err := c.log.Append(wal.Record{
				Kind:      wal.KindAbort,
				TxnID:     id,
				Timestamp: time.Now().UnixNano(),
			}); err != nil {
				return nil, fmt.Errorf("sweep unresolved txn %s: %w", id, err)
			}
			c.phase[id] = PhaseAborted
			result.Swept = append(result.Swept, txn)
		}
	}

	return result, nil
}

// branchPrepareWire is the binary envelope stored in a KindPrepare payload.
type branchPrepareWire struct {
	TxnID    string
	Index    uint32
	Count    uint32
	BranchID string
	Ops      []byte
	Undo     []byte
}

func encodeBranchPrepare(txnID string, index, count uint32, branch Branch) []byte {
	// txnLen u16 | txn | index u32 | count u32 | branchLen u16 | branchID |
	// opsLen u32 | ops | undoLen u32 | undo
	size := 2 + len(txnID) + 4 + 4 + 2 + len(branch.ID) + 4 + len(branch.Ops) + 4 + len(branch.Undo)
	buf := make([]byte, 0, size)
	var tmp4 [4]byte
	var tmp2 [2]byte

	binary.BigEndian.PutUint16(tmp2[:], uint16(len(txnID)))
	buf = append(buf, tmp2[:]...)
	buf = append(buf, txnID...)

	binary.BigEndian.PutUint32(tmp4[:], index)
	buf = append(buf, tmp4[:]...)
	binary.BigEndian.PutUint32(tmp4[:], count)
	buf = append(buf, tmp4[:]...)

	binary.BigEndian.PutUint16(tmp2[:], uint16(len(branch.ID)))
	buf = append(buf, tmp2[:]...)
	buf = append(buf, branch.ID...)

	binary.BigEndian.PutUint32(tmp4[:], uint32(len(branch.Ops)))
	buf = append(buf, tmp4[:]...)
	buf = append(buf, branch.Ops...)

	binary.BigEndian.PutUint32(tmp4[:], uint32(len(branch.Undo)))
	buf = append(buf, tmp4[:]...)
	buf = append(buf, branch.Undo...)
	return buf
}

func decodeBranchPrepare(payload []byte) (branchPrepareWire, error) {
	w := branchPrepareWire{}
	pos := 0
	need := func(n int) error {
		if pos+n > len(payload) {
			return errors.New("branch prepare payload truncated")
		}
		return nil
	}
	if err := need(2); err != nil {
		return w, err
	}
	txnLen := int(binary.BigEndian.Uint16(payload[pos:]))
	pos += 2
	if err := need(txnLen); err != nil {
		return w, err
	}
	w.TxnID = string(payload[pos : pos+txnLen])
	pos += txnLen

	if err := need(8); err != nil {
		return w, err
	}
	w.Index = binary.BigEndian.Uint32(payload[pos:])
	pos += 4
	w.Count = binary.BigEndian.Uint32(payload[pos:])
	pos += 4

	if err := need(2); err != nil {
		return w, err
	}
	branchLen := int(binary.BigEndian.Uint16(payload[pos:]))
	pos += 2
	if err := need(branchLen); err != nil {
		return w, err
	}
	w.BranchID = string(payload[pos : pos+branchLen])
	pos += branchLen

	if err := need(4); err != nil {
		return w, err
	}
	opsLen := int(binary.BigEndian.Uint32(payload[pos:]))
	pos += 4
	if err := need(opsLen); err != nil {
		return w, err
	}
	w.Ops = payload[pos : pos+opsLen]
	pos += opsLen

	if err := need(4); err != nil {
		return w, err
	}
	undoLen := int(binary.BigEndian.Uint32(payload[pos:]))
	pos += 4
	if err := need(undoLen); err != nil {
		return w, err
	}
	w.Undo = payload[pos : pos+undoLen]
	pos += undoLen

	if pos != len(payload) {
		return w, fmt.Errorf("branch prepare payload has %d trailing bytes", len(payload)-pos)
	}
	return w, nil
}

func cloneTxn(txn *Txn) *Txn {
	clone := &Txn{ID: txn.ID, CreatedAt: txn.CreatedAt, Branches: make([]Branch, len(txn.Branches))}
	for i, b := range txn.Branches {
		clone.Branches[i] = Branch{
			ID:   b.ID,
			Ops:  append([]byte(nil), b.Ops...),
			Undo: append([]byte(nil), b.Undo...),
		}
	}
	return clone
}

func contains(xs []string, target string) bool {
	for _, x := range xs {
		if x == target {
			return true
		}
	}
	return false
}
