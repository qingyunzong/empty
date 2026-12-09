package engine

import (
	"fmt"

	"prescreen.local/ps-db91cd2230/lock"
	"prescreen.local/ps-db91cd2230/twopc"
)

// Snapshot returns a deep copy of all shard tables.
func (e *Engine) Snapshot() map[lock.ShardID]map[string]int64 {
	e.applyMu.Lock()
	defer e.applyMu.Unlock()
	out := make(map[lock.ShardID]map[string]int64, len(e.shards))
	for sid, shard := range e.shards {
		values := make(map[string]int64, len(shard.data))
		for key, value := range shard.data {
			values[key] = value
		}
		out[sid] = values
	}
	return out
}

// TotalSum returns the sum of every value across all shards.
func (e *Engine) TotalSum() int64 {
	e.applyMu.Lock()
	defer e.applyMu.Unlock()
	var total int64
	for _, shard := range e.shards {
		for _, value := range shard.data {
			total += value
		}
	}
	return total
}

// SweptTxns returns the ids of transactions swept during recovery.
func (e *Engine) SweptTxns() []string {
	e.applyMu.Lock()
	defer e.applyMu.Unlock()
	ids := make([]string, 0, len(e.sweptTxn))
	for id := range e.sweptTxn {
		ids = append(ids, id)
	}
	return ids
}

// RedoCommit implements twopc.BranchExecutor: apply a committed branch during
// recovery. Application is idempotent per (txn, branch).
func (e *Engine) RedoCommit(txnID string, branch twopc.Branch) error {
	return e.applyBranch(txnID, branch.ID, branch.Ops)
}

// UndoSweep implements twopc.BranchExecutor for unresolved prepared branches.
//
// This engine rebuilds its tables exclusively from durable commit records, so
// a swept transaction's forward mutations were never materialized into the
// recovered tables and no compensation delta is applied. The sweep decision is
// still durably recorded by the coordinator and the sweep is tracked here.
// Deployments that apply mutations at prepare time should apply branch.Undo
// (the inverse ops / before-image) in this hook; the twopc recovery tests with
// a persistent participant demonstrate that compensation path.
func (e *Engine) UndoSweep(txnID string, _ twopc.Branch) error {
	e.applyMu.Lock()
	defer e.applyMu.Unlock()
	e.sweptTxn[txnID] = struct{}{}
	return nil
}

// applyCommitted applies all branches of a transaction after its commit record
// is durable. A decode failure of the engine's own payload is a fatal
// programming error.
func (e *Engine) applyCommitted(txnID string, branches []twopc.Branch) {
	for _, branch := range branches {
		if err := e.applyBranch(txnID, branch.ID, branch.Ops); err != nil {
			panic(fmt.Sprintf("engine: apply committed txn %s branch %s: %v", txnID, branch.ID, err))
		}
	}
}

// applyBranch applies additive ops to one shard. The appliedBranch set makes
// redo idempotent per (txn, shard branch).
func (e *Engine) applyBranch(txnID, shardID string, payload []byte) error {
	ops, err := DecodeOps(payload)
	if err != nil {
		return err
	}

	dedupKey := txnID + "\x00" + shardID
	e.applyMu.Lock()
	defer e.applyMu.Unlock()
	if _, done := e.appliedBranch[dedupKey]; done {
		return nil
	}
	shard := e.shardForLocked(lock.ShardID(shardID))
	for _, op := range ops {
		shard.data[op.Key] += op.Delta
	}
	e.appliedBranch[dedupKey] = struct{}{}
	return nil
}

// shardFor returns the shard, creating an empty one if absent. It takes the
// apply mutex because callers outside the lock-manager protocol read data.
func (e *Engine) shardFor(sid lock.ShardID) *Shard {
	e.applyMu.Lock()
	defer e.applyMu.Unlock()
	return e.shardForLocked(sid)
}

func (e *Engine) shardForLocked(sid lock.ShardID) *Shard {
	shard := e.shards[sid]
	if shard == nil {
		shard = &Shard{ID: sid, data: make(map[string]int64)}
		e.shards[sid] = shard
	}
	return shard
}
