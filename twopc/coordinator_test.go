package twopc_test

import (
	"encoding/json"
	"errors"
	"sync"
	"testing"

	"prescreen.local/ps-db91cd2230/twopc"
	"prescreen.local/ps-db91cd2230/wal"
)

type testOp struct {
	Key   string `json:"k"`
	Delta int64  `json:"d"`
}

func encodeOps(ops []testOp) []byte {
	b, err := json.Marshal(ops)
	if err != nil {
		panic(err)
	}
	return b
}

// storeExecutor is a persistent fake participant whose store survives
// coordinator reopen, modelling durable shard state with partial effects.
type storeExecutor struct {
	mu    sync.Mutex
	store map[string]int64
	redos []string
	undos []string
}

func (x *storeExecutor) RedoCommit(txnID string, branch twopc.Branch) error {
	x.mu.Lock()
	defer x.mu.Unlock()
	x.redos = append(x.redos, txnID+"/"+branch.ID)
	var ops []testOp
	if err := json.Unmarshal(branch.Ops, &ops); err != nil {
		return err
	}
	for _, op := range ops {
		x.store[branch.ID+"/"+op.Key] += op.Delta
	}
	return nil
}

func (x *storeExecutor) UndoSweep(txnID string, branch twopc.Branch) error {
	x.mu.Lock()
	defer x.mu.Unlock()
	x.undos = append(x.undos, txnID+"/"+branch.ID)
	var ops []testOp
	if err := json.Unmarshal(branch.Undo, &ops); err != nil {
		return err
	}
	for _, op := range ops {
		x.store[branch.ID+"/"+op.Key] += op.Delta
	}
	return nil
}

func newTxn(id string) *twopc.Txn {
	return &twopc.Txn{
		ID: id,
		Branches: []twopc.Branch{
			{
				ID:   "shard-0",
				Ops:  encodeOps([]testOp{{Key: "acct-a", Delta: -100}}),
				Undo: encodeOps([]testOp{{Key: "acct-a", Delta: +100}}),
			},
			{
				ID:   "shard-1",
				Ops:  encodeOps([]testOp{{Key: "acct-b", Delta: +100}}),
				Undo: encodeOps([]testOp{{Key: "acct-b", Delta: -100}}),
			},
		},
	}
}

func TestPrepareCommitAndRecoverRedo(t *testing.T) {
	dir := t.TempDir()
	coord, err := twopc.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	if err := coord.Prepare(newTxn("committed-1")); err != nil {
		t.Fatalf("prepare: %v", err)
	}
	if err := coord.Commit("committed-1"); err != nil {
		t.Fatalf("commit: %v", err)
	}
	if err := coord.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	reopened, err := twopc.Open(dir, wal.WithSync(false))
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()

	exec := &storeExecutor{store: map[string]int64{
		"shard-0/acct-a": 1000,
		"shard-1/acct-b": 1000,
	}}
	result, err := reopened.RecoverWith(exec)
	if err != nil {
		t.Fatalf("recover: %v", err)
	}
	if len(result.Committed) != 1 || result.Committed[0].ID != "committed-1" {
		t.Fatalf("expected 1 committed, got %+v", result.Committed)
	}
	if len(result.Swept) != 0 || len(result.Aborted) != 0 {
		t.Fatalf("unexpected sweep/abort: swept=%+v aborted=%+v", result.Swept, result.Aborted)
	}
	if got := exec.store["shard-0/acct-a"]; got != 900 {
		t.Fatalf("redo debit expected 900, got %d", got)
	}
	if got := exec.store["shard-1/acct-b"]; got != 1100 {
		t.Fatalf("redo credit expected 1100, got %d", got)
	}
	if len(exec.redos) != 2 {
		t.Fatalf("expected 2 branch redos, got %v", exec.redos)
	}
}

func TestPreparedOnlyIsSweptAndIdempotent(t *testing.T) {
	dir := t.TempDir()
	coord, err := twopc.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	if err := coord.Prepare(newTxn("doubt-1")); err != nil {
		t.Fatalf("prepare: %v", err)
	}
	if err := coord.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	reopened, err := twopc.Open(dir, wal.WithSync(false))
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	result, err := reopened.Recover()
	if err != nil {
		t.Fatalf("recover: %v", err)
	}
	if len(result.Swept) != 1 || result.Swept[0].ID != "doubt-1" {
		t.Fatalf("expected doubt-1 swept, got swept=%+v", result.Swept)
	}
	if len(result.Committed) != 0 || len(result.Aborted) != 0 {
		t.Fatalf("expected no committed/aborted, got committed=%+v aborted=%+v", result.Committed, result.Aborted)
	}
	if len(result.Swept[0].Branches) != 2 {
		t.Fatalf("swept txn should retain 2 branches, got %d", len(result.Swept[0].Branches))
	}

	second, err := reopened.Recover()
	if err != nil {
		t.Fatalf("second recover: %v", err)
	}
	if len(second.Swept) != 0 {
		t.Fatalf("second recovery should find no in-doubt txns, got %+v", second.Swept)
	}
	if len(second.Aborted) != 1 || second.Aborted[0].ID != "doubt-1" {
		t.Fatalf("expected doubt-1 now aborted, got %+v", second.Aborted)
	}
	if err := reopened.Close(); err != nil {
		t.Fatalf("close reopened: %v", err)
	}

	third, err := twopc.Open(dir, wal.WithSync(false))
	if err != nil {
		t.Fatalf("third open: %v", err)
	}
	defer third.Close()
	thirdResult, err := third.Recover()
	if err != nil {
		t.Fatalf("third recover: %v", err)
	}
	if len(thirdResult.Swept) != 0 || len(thirdResult.Aborted) != 1 {
		t.Fatalf("durable sweep abort not observed: swept=%+v aborted=%+v",
			thirdResult.Swept, thirdResult.Aborted)
	}
}

func TestSweepCompensatesPartialEffects(t *testing.T) {
	dir := t.TempDir()
	store := map[string]int64{
		"shard-0/acct-a": 1000,
		"shard-1/acct-b": 1000,
	}

	c1, err := twopc.Open(dir)
	if err != nil {
		t.Fatalf("open c1: %v", err)
	}
	txn := newTxn("partial-effects")
	if err := c1.Prepare(txn); err != nil {
		t.Fatalf("prepare: %v", err)
	}
	exec1 := &storeExecutor{store: store}
	for _, branch := range txn.Branches {
		if err := exec1.RedoCommit(txn.ID, branch); err != nil {
			t.Fatalf("partial apply: %v", err)
		}
	}
	if store["shard-0/acct-a"] != 900 || store["shard-1/acct-b"] != 1100 {
		t.Fatalf("pre-crash effects not applied: %v", store)
	}
	if err := c1.Close(); err != nil {
		t.Fatalf("close c1: %v", err)
	}

	c2, err := twopc.Open(dir, wal.WithSync(false))
	if err != nil {
		t.Fatalf("open c2: %v", err)
	}
	exec2 := &storeExecutor{store: store}
	result, err := c2.RecoverWith(exec2)
	if err != nil {
		t.Fatalf("recover with executor: %v", err)
	}
	if len(result.Swept) != 1 || result.Swept[0].ID != "partial-effects" {
		t.Fatalf("expected sweep of partial-effects, got %+v", result.Swept)
	}
	if store["shard-0/acct-a"] != 1000 || store["shard-1/acct-b"] != 1000 {
		t.Fatalf("compensation did not restore atomic baseline: %v", store)
	}
	if len(exec2.undos) != 2 {
		t.Fatalf("expected undo for both branches, got %v", exec2.undos)
	}
	if err := c2.Close(); err != nil {
		t.Fatalf("close c2: %v", err)
	}
}

func TestExplicitAbortRecorded(t *testing.T) {
	dir := t.TempDir()
	coord, err := twopc.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	if err := coord.Prepare(newTxn("will-abort")); err != nil {
		t.Fatalf("prepare: %v", err)
	}
	if err := coord.Abort("will-abort"); err != nil {
		t.Fatalf("abort: %v", err)
	}
	if err := coord.Abort("will-abort"); err != nil {
		t.Fatalf("idempotent abort: %v", err)
	}
	if err := coord.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	reopened, err := twopc.Open(dir, wal.WithSync(false))
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()
	result, err := reopened.Recover()
	if err != nil {
		t.Fatalf("recover: %v", err)
	}
	if len(result.Aborted) != 1 || result.Aborted[0].ID != "will-abort" {
		t.Fatalf("expected explicit abort, got %+v", result.Aborted)
	}
	if len(result.Swept) != 0 {
		t.Fatalf("aborted txn must not be swept: %+v", result.Swept)
	}
}

func TestAbortCommittedRejected(t *testing.T) {
	dir := t.TempDir()
	coord, err := twopc.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	defer coord.Close()
	if err := coord.Prepare(newTxn("c")); err != nil {
		t.Fatalf("prepare: %v", err)
	}
	if err := coord.Commit("c"); err != nil {
		t.Fatalf("commit: %v", err)
	}
	if err := coord.Abort("c"); !errors.Is(err, twopc.ErrAlreadyCommitted) {
		t.Fatalf("expected ErrAlreadyCommitted, got %v", err)
	}
}

func TestRecoverPartialBranchPrepareSwept(t *testing.T) {
	dir := t.TempDir()
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatalf("wal open: %v", err)
	}
	payload := twopc.EncodeBranchPrepareForTest("partial-branches", 0, 2, twopc.Branch{
		ID:   "shard-0",
		Ops:  []byte(`[{"k":"x","d":1}]`),
		Undo: []byte(`[{"k":"x","d":-1}]`),
	})
	if err := log.Append(wal.Record{
		Kind:    wal.KindPrepare,
		TxnID:   "partial-branches",
		Payload: payload,
	}); err != nil {
		t.Fatalf("append partial prepare: %v", err)
	}
	if err := log.Close(); err != nil {
		t.Fatalf("close wal: %v", err)
	}

	coord, err := twopc.Open(dir, wal.WithSync(false))
	if err != nil {
		t.Fatalf("coord open: %v", err)
	}
	defer coord.Close()
	result, err := coord.Recover()
	if err != nil {
		t.Fatalf("recover: %v", err)
	}
	if len(result.Swept) != 1 || result.Swept[0].ID != "partial-branches" {
		t.Fatalf("expected partial-branch txn swept, got %+v", result.Swept)
	}
	if len(result.Swept[0].Branches) != 1 || result.Swept[0].Branches[0].ID != "shard-0" {
		t.Fatalf("expected the single durable branch retained, got %+v", result.Swept[0].Branches)
	}
}

func TestRecoverEmptyLog(t *testing.T) {
	dir := t.TempDir()
	coord, err := twopc.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	defer coord.Close()
	result, err := coord.Recover()
	if err != nil {
		t.Fatalf("recover empty: %v", err)
	}
	if result == nil || len(result.Committed) != 0 || len(result.Swept) != 0 || len(result.Aborted) != 0 {
		t.Fatalf("empty log recovery should yield empty result, got %+v", result)
	}
}
