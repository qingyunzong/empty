package engine_test

import (
	"context"
	"fmt"
	"math/rand"
	"reflect"
	"testing"

	"prescreen.local/ps-db91cd2230/engine"
	"prescreen.local/ps-db91cd2230/lock"
	"prescreen.local/ps-db91cd2230/twopc"
)

func recoverySeed() map[lock.ShardID]map[string]int64 {
	return map[lock.ShardID]map[string]int64{
		"shard-0": {"a": 1000},
		"shard-1": {"b": 1000},
		"shard-2": {"c": 1000},
		"shard-3": {"d": 1000},
	}
}

func encodedBranch(t *testing.T, sid lock.ShardID, ops []engine.Op) twopc.Branch {
	t.Helper()
	payload, err := engine.EncodeOps(ops)
	if err != nil {
		t.Fatalf("encode ops: %v", err)
	}
	undo := make([]engine.Op, len(ops))
	for i, op := range ops {
		undo[i] = engine.Op{Key: op.Key, Delta: -op.Delta}
	}
	undoPayload, err := engine.EncodeOps(undo)
	if err != nil {
		t.Fatalf("encode undo: %v", err)
	}
	return twopc.Branch{ID: string(sid), Ops: payload, Undo: undoPayload}
}

// injectPrepared writes a durable prepare log for a transaction but never a
// commit decision: the log shape left by a crash in the 2PC window.
func injectPrepared(t *testing.T, e *engine.Engine, id string, branches []twopc.Branch) {
	t.Helper()
	if err := e.Coordinator().Prepare(&twopc.Txn{ID: id, Branches: branches}); err != nil {
		t.Fatalf("inject prepared %s: %v", id, err)
	}
}

// injectCommittedWithoutApply writes prepare+commit but skips applying the
// mutations to the live tables, modelling a crash after the commit point
// before/during application.
func injectCommittedWithoutApply(t *testing.T, e *engine.Engine, id string, branches []twopc.Branch) {
	t.Helper()
	if err := e.Coordinator().Prepare(&twopc.Txn{ID: id, Branches: branches}); err != nil {
		t.Fatalf("inject prepare %s: %v", id, err)
	}
	if err := e.Coordinator().Commit(id); err != nil {
		t.Fatalf("inject commit %s: %v", id, err)
	}
}

func TestCrashRecoverySweepAndRedo(t *testing.T) {
	dir := t.TempDir()
	seed := recoverySeed()

	e1, err := engine.Open(dir, engine.WithSeed(seed), engine.WithWALSync(true))
	if err != nil {
		t.Fatalf("open e1: %v", err)
	}
	ctx := context.Background()

	// Two normally committed composite transfers.
	if _, err := e1.Update(ctx, engine.Request{ID: "t1", Branches: []engine.BranchRequest{
		{Shard: "shard-0", Key: "a", Delta: -10},
		{Shard: "shard-1", Key: "b", Delta: +10},
	}}); err != nil {
		t.Fatalf("t1: %v", err)
	}
	if _, err := e1.Update(ctx, engine.Request{ID: "t2", Branches: []engine.BranchRequest{
		{Shard: "shard-2", Key: "c", Delta: -20},
		{Shard: "shard-3", Key: "d", Delta: +20},
	}}); err != nil {
		t.Fatalf("t2: %v", err)
	}

	// Unresolved prepared branch set (crash before commit): must be swept.
	injectPrepared(t, e1, "doubt-1", []twopc.Branch{
		encodedBranch(t, "shard-0", []engine.Op{{Key: "a", Delta: -999}}),
		encodedBranch(t, "shard-1", []engine.Op{{Key: "b", Delta: +999}}),
	})

	// Committed but not applied before the crash: must be redone on restart.
	injectCommittedWithoutApply(t, e1, "lost-apply-1", []twopc.Branch{
		encodedBranch(t, "shard-2", []engine.Op{{Key: "c", Delta: -30}}),
		encodedBranch(t, "shard-3", []engine.Op{{Key: "d", Delta: +30}}),
	})

	if err := e1.Close(); err != nil {
		t.Fatalf("close e1: %v", err)
	}

	// Restart: recovery sweeps doubt-1 and redos t1, t2, lost-apply-1.
	e2, err := engine.Open(dir, engine.WithSeed(seed), engine.WithWALSync(true))
	if err != nil {
		t.Fatalf("open e2: %v", err)
	}
	res := e2.LastRecovery()
	committedIDs := make([]string, 0, len(res.Committed))
	for _, txn := range res.Committed {
		committedIDs = append(committedIDs, txn.ID)
	}
	sweptIDs := make([]string, 0, len(res.Swept))
	for _, txn := range res.Swept {
		sweptIDs = append(sweptIDs, txn.ID)
	}
	if !reflect.DeepEqual(committedIDs, []string{"t1", "t2", "lost-apply-1"}) {
		t.Fatalf("committed redo order = %v", committedIDs)
	}
	if !reflect.DeepEqual(sweptIDs, []string{"doubt-1"}) {
		t.Fatalf("swept ids = %v", sweptIDs)
	}

	want := map[lock.ShardID]map[string]int64{
		"shard-0": {"a": 990}, // 1000 - 10; doubt -999 excluded
		"shard-1": {"b": 1010},
		"shard-2": {"c": 950}, // 1000 - 20 (t2) - 30 (lost-apply)
		"shard-3": {"d": 1050},
	}
	if got := e2.Snapshot(); !reflect.DeepEqual(got, want) {
		t.Fatalf("post-recovery state mismatch:\n got=%v\nwant=%v", got, want)
	}
	if sum := e2.TotalSum(); sum != 4000 {
		t.Fatalf("total sum = %d, want 4000", sum)
	}
	if err := e2.Close(); err != nil {
		t.Fatalf("close e2: %v", err)
	}

	// Third start: the sweep abort is durable, so nothing new is swept and the
	// state is stable.
	e3, err := engine.Open(dir, engine.WithSeed(seed), engine.WithWALSync(true))
	if err != nil {
		t.Fatalf("open e3: %v", err)
	}
	defer e3.Close()
	res3 := e3.LastRecovery()
	if len(res3.Swept) != 0 {
		t.Fatalf("second restart swept again: %v", res3.Swept)
	}
	if len(res3.Aborted) != 1 || res3.Aborted[0].ID != "doubt-1" {
		t.Fatalf("doubt-1 should be durably aborted, got %+v", res3.Aborted)
	}
	if got := e3.Snapshot(); !reflect.DeepEqual(got, want) {
		t.Fatalf("state changed on second restart:\n got=%v\nwant=%v", got, want)
	}
}

// TestCrashRecoveryChaosGenerations repeatedly runs a generation of
// concurrent-ish sequential transfers plus an injected unresolved txn and a
// committed-but-unapplied txn, then "crashes" (drops the engine) and reopens.
// Every restart must reconstruct exactly the cumulative committed state.
func TestCrashRecoveryChaosGenerations(t *testing.T) {
	dir := t.TempDir()
	seed := recoverySeed()
	expected := deepCopySeed(seed)
	rng := rand.New(rand.NewSource(99))
	ctx := context.Background()

	const generations = 6
	const transfersPerGen = 12

	for gen := 0; gen < generations; gen++ {
		e, err := engine.Open(dir,
			engine.WithSeed(seed),
			engine.WithWALSync(true),
			engine.WithLockPolicy(lock.VictimLeastWork),
		)
		if err != nil {
			t.Fatalf("gen %d open: %v", gen, err)
		}

		for i := 0; i < transfersPerGen; i++ {
			// Random pair of the four accounts, amounts small relative to 1000.
			from := rng.Intn(4)
			to := rng.Intn(4)
			for to == from {
				to = rng.Intn(4)
			}
			amount := int64(1 + rng.Intn(40))
			fromSID, fromKey := accountByIndex(from)
			toSID, toKey := accountByIndex(to)
			req := engine.Request{Branches: []engine.BranchRequest{
				{Shard: fromSID, Key: fromKey, Delta: -amount},
				{Shard: toSID, Key: toKey, Delta: +amount},
			}}
			if rng.Intn(2) == 0 {
				req.Branches[0], req.Branches[1] = req.Branches[1], req.Branches[0]
			}
			if _, err := e.UpdateWithRetry(ctx, req, 64); err != nil {
				t.Fatalf("gen %d transfer %d: %v", gen, i, err)
			}
			// Update succeeded durably and applied: fold into expected.
			expected[fromSID][fromKey] -= amount
			expected[toSID][toKey] += amount
		}

		// In-doubt txn: its deltas must never appear in recovered state.
		doubtID := fmt.Sprintf("doubt-g%d", gen)
		injectPrepared(t, e, doubtID, []twopc.Branch{
			encodedBranch(t, "shard-0", []engine.Op{{Key: "a", Delta: -500}}),
			encodedBranch(t, "shard-1", []engine.Op{{Key: "b", Delta: +500}}),
		})

		// Committed after the commit record but application is lost with crash.
		lostID := fmt.Sprintf("lost-g%d", gen)
		lostAmount := int64(5 + rng.Intn(25))
		injectCommittedWithoutApply(t, e, lostID, []twopc.Branch{
			encodedBranch(t, "shard-2", []engine.Op{{Key: "c", Delta: -lostAmount}}),
			encodedBranch(t, "shard-3", []engine.Op{{Key: "d", Delta: +lostAmount}}),
		})
		expected["shard-2"]["c"] -= lostAmount
		expected["shard-3"]["d"] += lostAmount

		// Simulate process crash: close handles (records are fsynced) and drop
		// all in-memory tables.
		if err := e.Close(); err != nil {
			t.Fatalf("gen %d close: %v", gen, err)
		}

		recovered, err := engine.Open(dir, engine.WithSeed(seed), engine.WithWALSync(true))
		if err != nil {
			t.Fatalf("gen %d reopen: %v", gen, err)
		}
		got := recovered.Snapshot()
		if !reflect.DeepEqual(got, expected) {
			t.Fatalf("gen %d recovered state mismatch:\n got=%v\nwant=%v", gen, got, expected)
		}
		if len(recovered.LastRecovery().Swept) != 1 ||
			recovered.LastRecovery().Swept[0].ID != doubtID {
			t.Fatalf("gen %d expected sweep of %s, got %+v",
				gen, doubtID, recovered.LastRecovery().Swept)
		}
		if err := recovered.Close(); err != nil {
			t.Fatalf("gen %d recovered close: %v", gen, err)
		}
	}
}

func accountByIndex(i int) (lock.ShardID, string) {
	switch i {
	case 0:
		return "shard-0", "a"
	case 1:
		return "shard-1", "b"
	case 2:
		return "shard-2", "c"
	default:
		return "shard-3", "d"
	}
}

func deepCopySeed(seed map[lock.ShardID]map[string]int64) map[lock.ShardID]map[string]int64 {
	out := make(map[lock.ShardID]map[string]int64, len(seed))
	for sid, kv := range seed {
		cp := make(map[string]int64, len(kv))
		for k, v := range kv {
			cp[k] = v
		}
		out[sid] = cp
	}
	return out
}
