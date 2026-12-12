package taskstate

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

type testClock struct {
	ns atomic.Int64
}

func newTestClock(t time.Time) *testClock {
	c := &testClock{}
	c.ns.Store(t.UnixNano())
	return c
}

func (c *testClock) Now() time.Time {
	return time.Unix(0, c.ns.Load()).UTC()
}

func (c *testClock) Add(d time.Duration) {
	c.ns.Add(int64(d))
}

func openTestStore(t *testing.T, path string, opts ...Option) *Store {
	t.Helper()
	st, err := Open(path, opts...)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() {
		if err := st.Close(); err != nil {
			t.Errorf("Close: %v", err)
		}
	})
	return st
}

func TestLifecycleAndRestart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "tasks.wal")
	clock := newTestClock(time.Date(2026, 1, 2, 3, 4, 5, 0, time.UTC))
	st := openTestStore(t, path, WithClock(clock.Now))

	if err := st.Create("job-1", []byte("input")); err != nil {
		t.Fatal(err)
	}
	if err := st.Create("job-1", nil); !errors.Is(err, ErrExists) {
		t.Fatalf("duplicate Create = %v, want ErrExists", err)
	}

	lease, err := st.Claim("executor-a", 10*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	if lease.TaskID != "job-1" || lease.Token == 0 {
		t.Fatalf("unexpected lease: %+v", lease)
	}
	if _, err := st.Claim("executor-b", time.Second); !errors.Is(err, ErrNoPending) {
		t.Fatalf("second Claim = %v, want ErrNoPending", err)
	}

	clock.Add(4 * time.Second)
	renewed, err := st.Renew(lease, 10*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	if renewed.Token != lease.Token || !renewed.ExpiresAt.After(lease.ExpiresAt) {
		t.Fatalf("bad renewal: old=%+v new=%+v", lease, renewed)
	}

	if err := st.Commit(renewed, []byte("answer")); err != nil {
		t.Fatal(err)
	}
	if err := st.Commit(renewed, []byte("answer")); err != nil {
		t.Fatalf("idempotent commit: %v", err)
	}
	if err := st.Commit(renewed, []byte("different")); !errors.Is(err, ErrCommitConflict) {
		t.Fatalf("conflicting commit = %v", err)
	}
	if _, err := st.Claim("executor-c", time.Second); !errors.Is(err, ErrNoPending) {
		t.Fatalf("claim completed task = %v, want ErrNoPending", err)
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}

	st2, err := Open(path, WithClock(clock.Now))
	if err != nil {
		t.Fatal(err)
	}
	defer st2.Close()
	task, err := st2.Get("job-1")
	if err != nil {
		t.Fatal(err)
	}
	if task.State != StateCompleted || string(task.Result) != "answer" || string(task.Payload) != "input" {
		t.Fatalf("recovered task = %+v", task)
	}
	if task.Owner != "executor-a" || task.Token != renewed.Token {
		t.Fatalf("terminal ownership lost: %+v", task)
	}
	if _, err := st2.Claim("executor-d", time.Second); !errors.Is(err, ErrNoPending) {
		t.Fatalf("completed task resurrected: %v", err)
	}
}

func TestLeaseExpiryAndFencing(t *testing.T) {
	path := filepath.Join(t.TempDir(), "fencing.wal")
	clock := newTestClock(time.Date(2026, 2, 1, 0, 0, 0, 0, time.UTC))
	st := openTestStore(t, path, WithClock(clock.Now), WithDurability(DurabilityProcess))

	if err := st.Create("task", nil); err != nil {
		t.Fatal(err)
	}
	first, err := st.Claim("old", 10*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	clock.Add(10 * time.Second) // expiry is exclusive
	if _, err := st.Renew(first, time.Second); !errors.Is(err, ErrLeaseExpired) {
		t.Fatalf("renew at expiry = %v, want ErrLeaseExpired", err)
	}
	if err := st.Commit(first, []byte("late")); !errors.Is(err, ErrLeaseExpired) {
		t.Fatalf("commit at expiry = %v, want ErrLeaseExpired", err)
	}

	second, err := st.Claim("new", 10*time.Second)
	if err != nil {
		t.Fatalf("reclaim expired lease: %v", err)
	}
	if second.TaskID != first.TaskID || second.Token <= first.Token {
		t.Fatalf("fencing token did not advance: first=%+v second=%+v", first, second)
	}
	if err := st.Commit(first, []byte("old")); !errors.Is(err, ErrLeaseLost) {
		t.Fatalf("stale commit = %v, want ErrLeaseLost", err)
	}
	if err := st.Commit(second, []byte("new")); err != nil {
		t.Fatal(err)
	}
	if err := st.Commit(first, []byte("old")); !errors.Is(err, ErrTerminal) {
		t.Fatalf("commit after reassignment = %v, want ErrTerminal", err)
	}
	task, err := st.Get("task")
	if err != nil {
		t.Fatal(err)
	}
	if task.State != StateCompleted || string(task.Result) != "new" {
		t.Fatalf("terminal task changed: %+v", task)
	}
}

func TestExpiredLeaseAcrossRestartCannotCommit(t *testing.T) {
	path := filepath.Join(t.TempDir(), "restart-fence.wal")
	clock := newTestClock(time.Date(2026, 3, 1, 0, 0, 0, 0, time.UTC))
	st, err := Open(path, WithClock(clock.Now), WithDurability(DurabilityProcess))
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Create("task", nil); err != nil {
		t.Fatal(err)
	}
	old, err := st.Claim("old", 10*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}

	clock.Add(11 * time.Second)
	st, err = Open(path, WithClock(clock.Now))
	if err != nil {
		t.Fatal(err)
	}
	defer st.Close()

	if err := st.Commit(old, []byte("old")); !errors.Is(err, ErrLeaseExpired) {
		t.Fatalf("commit after restart = %v, want ErrLeaseExpired", err)
	}
	fresh, err := st.Claim("new", 10*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	if fresh.Token <= old.Token {
		t.Fatalf("token did not increase: old=%d new=%d", old.Token, fresh.Token)
	}
	if err := st.Commit(old, []byte("old")); !errors.Is(err, ErrLeaseLost) {
		t.Fatalf("old commit after reclaim = %v, want ErrLeaseLost", err)
	}
	if err := st.Commit(fresh, []byte("fresh")); err != nil {
		t.Fatal(err)
	}
}

func TestReleaseReclaimsWithNewFence(t *testing.T) {
	st := openTestStore(t, filepath.Join(t.TempDir(), "release.wal"),
		WithDurability(DurabilityProcess))
	if err := st.Create("task", nil); err != nil {
		t.Fatal(err)
	}
	first, err := st.Claim("a", time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Release(first); err != nil {
		t.Fatal(err)
	}
	second, err := st.Claim("b", time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	if second.Token == first.Token {
		t.Fatal("release did not advance fencing token")
	}
	if err := st.Commit(first, nil); !errors.Is(err, ErrLeaseLost) {
		t.Fatalf("stale commit = %v", err)
	}
	if err := st.Commit(second, nil); err != nil {
		t.Fatal(err)
	}
}

func TestFailedAndCancelledTasksStayTerminal(t *testing.T) {
	path := filepath.Join(t.TempDir(), "terminal.wal")
	st := openTestStore(t, path, WithDurability(DurabilityProcess))

	if err := st.Create("failed", nil); err != nil {
		t.Fatal(err)
	}
	lease, err := st.Claim("worker", time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Fail(lease, "boom"); err != nil {
		t.Fatal(err)
	}
	if err := st.Fail(lease, "boom"); err != nil {
		t.Fatalf("idempotent fail: %v", err)
	}
	if err := st.Fail(lease, "different"); !errors.Is(err, ErrTerminal) {
		t.Fatalf("second fail = %v", err)
	}
	if err := st.Commit(lease, nil); !errors.Is(err, ErrTerminal) {
		t.Fatalf("commit failed task = %v", err)
	}

	if err := st.Create("cancelled", nil); err != nil {
		t.Fatal(err)
	}
	if err := st.Cancel("cancelled", "obsolete"); err != nil {
		t.Fatal(err)
	}
	if err := st.Cancel("cancelled", "obsolete"); err != nil {
		t.Fatalf("idempotent cancel: %v", err)
	}
	if _, err := st.Claim("worker", time.Minute); !errors.Is(err, ErrNoPending) {
		t.Fatalf("terminal task claimable: %v", err)
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}

	st2, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer st2.Close()
	failed, err := st2.Get("failed")
	if err != nil || failed.State != StateFailed || failed.Reason != "boom" {
		t.Fatalf("failed task after restart: %+v, %v", failed, err)
	}
	cancelled, err := st2.Get("cancelled")
	if err != nil || cancelled.State != StateCancelled || cancelled.Reason != "obsolete" {
		t.Fatalf("cancelled task after restart: %+v, %v", cancelled, err)
	}
	if _, err := st2.Claim("worker", time.Minute); !errors.Is(err, ErrNoPending) {
		t.Fatalf("terminal task resurrected after restart: %v", err)
	}
}

func TestConcurrentClaimsAndCommitsAreUnique(t *testing.T) {
	const (
		tasks   = 3000
		workers = 16
	)
	path := filepath.Join(t.TempDir(), "concurrent.wal")
	st := openTestStore(t, path,
		WithDurability(DurabilityProcess),
		WithMaxBatchBytes(64<<10),
	)
	for i := 0; i < tasks; i++ {
		if err := st.Create(fmt.Sprintf("task-%04d", i), []byte{byte(i)}); err != nil {
			t.Fatal(err)
		}
	}

	type got struct {
		lease Lease
		task  string
	}
	results := make(chan got, tasks)
	errCh := make(chan error, workers)
	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			owner := fmt.Sprintf("worker-%02d", worker)
			for {
				lease, err := st.Claim(owner, time.Minute)
				if errors.Is(err, ErrNoPending) {
					return
				}
				if err != nil {
					errCh <- err
					return
				}
				if err := st.Commit(lease, []byte(lease.TaskID)); err != nil {
					errCh <- err
					return
				}
				results <- got{lease: lease, task: lease.TaskID}
			}
		}(w)
	}
	wg.Wait()
	close(results)
	close(errCh)
	for err := range errCh {
		t.Errorf("worker: %v", err)
	}

	seenTasks := make(map[string]Lease, tasks)
	seenTokens := make(map[uint64]string, tasks)
	for r := range results {
		if _, exists := seenTasks[r.task]; exists {
			t.Errorf("task %s was claimed twice", r.task)
		}
		if other, exists := seenTokens[r.lease.Token]; exists {
			t.Errorf("token %d shared by %s and %s", r.lease.Token, other, r.task)
		}
		seenTasks[r.task] = r.lease
		seenTokens[r.lease.Token] = r.task
	}
	if len(seenTasks) != tasks {
		t.Fatalf("claimed %d unique tasks, want %d", len(seenTasks), tasks)
	}
	stats := st.Stats()
	if stats.Completed != tasks || stats.Pending != 0 || stats.Leased != 0 {
		t.Fatalf("stats after concurrent run: %+v", stats)
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}

	st2, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer st2.Close()
	stats = st2.Stats()
	if stats.Completed != tasks || stats.Pending != 0 || stats.Leased != 0 {
		t.Fatalf("stats after restart: %+v", stats)
	}
}

func TestConcurrentExpiryAndClaimNeverDoubleOwns(t *testing.T) {
	clock := newTestClock(time.Date(2026, 4, 1, 0, 0, 0, 0, time.UTC))
	st := openTestStore(t, filepath.Join(t.TempDir(), "race-fence.wal"),
		WithClock(clock.Now), WithDurability(DurabilityProcess))

	for i := 0; i < 250; i++ {
		id := fmt.Sprintf("t-%d", i)
		if err := st.Create(id, nil); err != nil {
			t.Fatal(err)
		}
		old, err := st.Claim("old", 10*time.Second)
		if err != nil {
			t.Fatal(err)
		}
		clock.Add(10 * time.Second)

		var oldErr, newErr error
		var fresh Lease
		var wg sync.WaitGroup
		wg.Add(2)
		go func() {
			defer wg.Done()
			oldErr = st.Commit(old, []byte("old"))
		}()
		go func() {
			defer wg.Done()
			fresh, newErr = st.Claim("new", 10*time.Second)
		}()
		wg.Wait()
		if oldErr == nil {
			t.Fatalf("%s: stale executor committed after expiry", id)
		}
		if newErr != nil {
			t.Fatalf("%s: fresh claim failed: %v", id, newErr)
		}
		if fresh.TaskID != id || fresh.Token <= old.Token {
			t.Fatalf("%s: bad replacement lease old=%+v new=%+v", id, old, fresh)
		}
		if err := st.Commit(fresh, []byte("new")); err != nil {
			t.Fatal(err)
		}
	}
}

func TestStoreLock(t *testing.T) {
	path := filepath.Join(t.TempDir(), "locked.wal")
	st1, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer st1.Close()
	if _, err := Open(path); !errors.Is(err, ErrLocked) {
		t.Fatalf("second Open = %v, want ErrLocked", err)
	}
}

func TestEmptyInputValidation(t *testing.T) {
	st := openTestStore(t, filepath.Join(t.TempDir(), "validation.wal"))
	if err := st.Create("", nil); !errors.Is(err, ErrInvalid) {
		t.Fatalf("empty ID = %v", err)
	}
	if err := st.Create("x", nil); err != nil {
		t.Fatal(err)
	}
	if _, err := st.Claim("", time.Second); !errors.Is(err, ErrInvalid) {
		t.Fatalf("empty owner = %v", err)
	}
	if _, err := st.Claim("x", 0); !errors.Is(err, ErrInvalid) {
		t.Fatalf("zero ttl = %v", err)
	}
	if _, err := st.Get("missing"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("missing Get = %v", err)
	}
}

func TestTailRecordTruncation(t *testing.T) {
	path := filepath.Join(t.TempDir(), "tail.wal")
	st, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Create("done", []byte("payload")); err != nil {
		t.Fatal(err)
	}
	lease, err := st.Claim("worker", time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Commit(lease, []byte("result")); err != nil {
		t.Fatal(err)
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}

	cases := []struct {
		name string
		tail []byte
	}{
		{name: "partial header", tail: []byte{'P', 'T', 'S', '1', recordClaim, 0}},
		{name: "partial payload", tail: makePartialPayloadRecord()},
		{name: "bad checksum", tail: makeBadChecksumRecord()},
		{name: "zero fill", tail: make([]byte, 97)},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			f, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0)
			if err != nil {
				t.Fatal(err)
			}
			if _, err := f.Write(tc.tail); err != nil {
				t.Fatal(err)
			}
			if err := f.Close(); err != nil {
				t.Fatal(err)
			}

			st, err := Open(path)
			if err != nil {
				t.Fatalf("Open after torn tail: %v", err)
			}
			defer st.Close()
			if got := st.Recovery().TruncatedBytes; got != int64(len(tc.tail)) {
				t.Fatalf("truncated %d bytes, want %d", got, len(tc.tail))
			}
			task, err := st.Get("done")
			if err != nil {
				t.Fatal(err)
			}
			if task.State != StateCompleted || string(task.Result) != "result" {
				t.Fatalf("completed task resurrected or lost: %+v", task)
			}
			if _, err := st.Claim("other", time.Minute); !errors.Is(err, ErrNoPending) {
				t.Fatalf("completed task claimable after recovery: %v", err)
			}
		})
	}
}

func makePartialPayloadRecord() []byte {
	hdr := make([]byte, recordHeaderSize)
	copy(hdr[0:4], recordMagic[:])
	hdr[4] = recordComplete
	putUint64(hdr[8:16], 99)
	hdr[16] = 50 // claims 50 payload bytes, but only 3 follow
	return append(hdr, 1, 2, 3)
}

func makeBadChecksumRecord() []byte {
	hdr := make([]byte, recordHeaderSize)
	copy(hdr[0:4], recordMagic[:])
	hdr[4] = recordClaim
	putUint64(hdr[8:16], 99)
	hdr[16] = 3
	putUint32(hdr[20:24], 0xdeadbeef)
	return append(hdr, 1, 2, 3)
}

func putUint32(b []byte, v uint32) {
	b[0] = byte(v)
	b[1] = byte(v >> 8)
	b[2] = byte(v >> 16)
	b[3] = byte(v >> 24)
}

func TestCorruptPrefixIsRejected(t *testing.T) {
	path := filepath.Join(t.TempDir(), "corrupt.wal")
	st, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Create("keep", nil); err != nil {
		t.Fatal(err)
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("not a wal"), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := Open(path); !errors.Is(err, ErrCorrupt) {
		t.Fatalf("Open corrupt header = %v, want ErrCorrupt", err)
	}
}

func TestRecoveryAtEveryTruncationPoint(t *testing.T) {
	dir := t.TempDir()
	source := filepath.Join(dir, "source.wal")
	st, err := Open(source, WithDurability(DurabilityProcess))
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Create("a", []byte("payload-a")); err != nil {
		t.Fatal(err)
	}
	if err := st.Create("b", nil); err != nil {
		t.Fatal(err)
	}
	if err := st.Create("c", []byte("payload-c")); err != nil {
		t.Fatal(err)
	}
	lease, err := st.Claim("worker", time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := st.Renew(lease, time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := st.Commit(lease, []byte("done")); err != nil {
		t.Fatal(err)
	}
	if err := st.Release(lease); !errors.Is(err, ErrTerminal) {
		t.Fatalf("release completed task = %v", err)
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}

	data, err := os.ReadFile(source)
	if err != nil {
		t.Fatal(err)
	}
	if len(data) <= walHeaderSize+recordHeaderSize {
		t.Fatalf("test WAL unexpectedly short: %d", len(data))
	}
	for cut := walHeaderSize; cut <= len(data); cut++ {
		path := filepath.Join(dir, fmt.Sprintf("cut-%04d.wal", cut))
		if err := os.WriteFile(path, data[:cut], 0o600); err != nil {
			t.Fatal(err)
		}
		st, err := Open(path)
		if err != nil {
			t.Fatalf("Open prefix %d/%d: %v", cut, len(data), err)
		}
		stats := st.Stats()
		if stats.Total > 3 {
			t.Fatalf("prefix %d produced impossible task count %d", cut, stats.Total)
		}
		if got := st.Recovery().TruncatedBytes; got < 0 || got > int64(cut)-walHeaderSize {
			t.Fatalf("prefix %d/%d reports impossible truncation %d", cut, len(data), got)
		}
		if err := st.Close(); err != nil {
			t.Fatal(err)
		}
	}
}

func TestSnapshotCompactionAndRestart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "compact.wal")
	clock := newTestClock(time.Date(2026, 5, 1, 0, 0, 0, 0, time.UTC))
	st := openTestStore(t, path,
		WithClock(clock.Now),
		WithDurability(DurabilityProcess))

	const n = 300
	for i := 0; i < n; i++ {
		if err := st.Create(fmt.Sprintf("task-%03d", i), []byte{byte(i)}); err != nil {
			t.Fatal(err)
		}
	}
	leases := make([]Lease, 0, 150)
	for i := 0; i < 150; i++ {
		l, err := st.Claim(fmt.Sprintf("w-%d", i%7), time.Hour)
		if err != nil {
			t.Fatal(err)
		}
		leases = append(leases, l)
	}
	for i := range leases {
		switch {
		case i < 80:
			if err := st.Commit(leases[i], []byte(fmt.Sprintf("r-%d", i))); err != nil {
				t.Fatal(err)
			}
		case i < 120:
			if err := st.Release(leases[i]); err != nil {
				t.Fatal(err)
			}
		}
	}
	if err := st.Cancel("task-299", "not needed"); err != nil {
		t.Fatal(err)
	}
	before := taskMap(t, st)
	beforeStats := st.Stats()

	if err := st.Compact(); err != nil {
		t.Fatal(err)
	}
	afterStats := st.Stats()
	if afterStats.SnapshotSeq != beforeStats.LastSeq {
		t.Fatalf("snapshot seq = %d, want %d", afterStats.SnapshotSeq, beforeStats.LastSeq)
	}
	if afterStats.WALBytes > walHeaderSize {
		t.Fatalf("WAL not truncated: %d bytes", afterStats.WALBytes)
	}
	if got := taskMap(t, st); !sameTasks(before, got) {
		t.Fatal("state changed during compaction")
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}

	st2, err := Open(path, WithClock(clock.Now))
	if err != nil {
		t.Fatal(err)
	}
	defer st2.Close()
	if got := taskMap(t, st2); !sameTasks(before, got) {
		t.Fatal("snapshot restart changed task state")
	}
	if got := st2.Recovery().SnapshotSeq; got != beforeStats.LastSeq {
		t.Fatalf("recovered snapshot seq = %d, want %d", got, beforeStats.LastSeq)
	}

	if err := st2.Create("post-snapshot", []byte("new")); err != nil {
		t.Fatal(err)
	}
	var post Lease
	for i := 0; i < beforeStats.Pending+1; i++ {
		l, err := st2.Claim("after", time.Hour)
		if err != nil {
			t.Fatal(err)
		}
		if l.TaskID == "post-snapshot" {
			post = l
			break
		}
		if err := st2.Release(l); err != nil {
			t.Fatal(err)
		}
	}
	if post.TaskID == "" {
		t.Fatal("did not claim post-snapshot task")
	}
	if err := st2.Commit(post, []byte("ok")); err != nil {
		t.Fatal(err)
	}
	if err := st2.Close(); err != nil {
		t.Fatal(err)
	}
	st3, err := Open(path, WithClock(clock.Now))
	if err != nil {
		t.Fatal(err)
	}
	defer st3.Close()
	got, err := st3.Get("post-snapshot")
	if err != nil || got.State != StateCompleted {
		t.Fatalf("post-snapshot task: %+v, %v", got, err)
	}
}

func TestSnapshotSupersedesOldWAL(t *testing.T) {
	// Simulate a crash after the snapshot rename but before the WAL truncation.
	path := filepath.Join(t.TempDir(), "interrupted-compact.wal")
	st := openTestStore(t, path, WithDurability(DurabilityProcess))
	if err := st.Create("a", []byte("payload")); err != nil {
		t.Fatal(err)
	}
	l, err := st.Claim("owner", time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if err := st.Commit(l, []byte("done")); err != nil {
		t.Fatal(err)
	}
	if err := st.Create("b", nil); err != nil {
		t.Fatal(err)
	}
	st.mu.Lock()
	body, seq := st.encodeSnapshotLocked()
	st.mu.Unlock()
	if err := writeSnapshot(path, seq, body); err != nil {
		t.Fatal(err)
	}
	if err := st.Close(); err != nil {
		t.Fatal(err)
	}

	st2, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer st2.Close()
	a, err := st2.Get("a")
	if err != nil || a.State != StateCompleted || string(a.Result) != "done" {
		t.Fatalf("task a = %+v, %v", a, err)
	}
	if _, err := st2.Get("b"); err != nil {
		t.Fatalf("task b missing: %v", err)
	}
}

func taskMap(t *testing.T, st *Store) map[string]Task {
	t.Helper()
	out := make(map[string]Task)
	for _, task := range st.Tasks() {
		out[task.ID] = task
	}
	return out
}

func sameTasks(a, b map[string]Task) bool {
	if len(a) != len(b) {
		return false
	}
	for id, x := range a {
		y, ok := b[id]
		if !ok || x.State != y.State || string(x.Payload) != string(y.Payload) ||
			string(x.Result) != string(y.Result) || x.Owner != y.Owner ||
			x.Token != y.Token || x.Reason != y.Reason {
			return false
		}
	}
	return true
}

func TestCrashAfterAcknowledgedCommit(t *testing.T) {
	if os.Getenv("TASKSTATE_CRASH_HELPER") != "" {
		t.Skip("helper is run as a subprocess")
	}
	path := filepath.Join(t.TempDir(), "crash.wal")
	cmd := helperCommand(t, path)
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("helper: %v\n%s", err, out)
	}
	if !containsLine(out, "ACK") {
		t.Fatalf("helper did not acknowledge commit:\n%s", out)
	}

	st, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer st.Close()
	task, err := st.Get("crash-task")
	if err != nil {
		t.Fatal(err)
	}
	if task.State != StateCompleted || string(task.Result) != "durable" {
		t.Fatalf("acknowledged commit lost: %+v", task)
	}
	if _, err := st.Claim("other", time.Minute); !errors.Is(err, ErrNoPending) {
		t.Fatalf("completed task resurrected after crash: %v", err)
	}
}

func containsLine(out []byte, line string) bool {
	for _, l := range bytesSplitLines(out) {
		if l == line {
			return true
		}
	}
	return false
}

func bytesSplitLines(b []byte) []string {
	var out []string
	start := 0
	for i, c := range b {
		if c == '\n' {
			out = append(out, string(b[start:i]))
			start = i + 1
		}
	}
	if start < len(b) {
		out = append(out, string(b[start:]))
	}
	return out
}
