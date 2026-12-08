package detsched

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"testing"
)

func newTestLog(t *testing.T, sync bool) (*Log, string) {
	t.Helper()
	path := filepath.Join(t.TempDir(), "seq.log")
	l, err := OpenLog(path, WithSync(sync))
	if err != nil {
		t.Fatalf("OpenLog: %v", err)
	}
	return l, path
}

// TestGraphConflictEdges checks the three conflict classes and the absence of
// read-read edges, plus the invariant that every edge follows sequence order.
func TestGraphConflictEdges(t *testing.T) {
	recs := []Record{
		{Seq: 1, Writes: []KV{{Key: []byte("a")}}},                                            // 0 writer a
		{Seq: 2, Reads: [][]byte{[]byte("a")}},                                                // 1 RAW reader a
		{Seq: 3, Writes: []KV{{Key: []byte("a")}}},                                            // 2 WAW/WAR on a
		{Seq: 4, Reads: [][]byte{[]byte("b")}},                                                // 3 reader b (no conflict)
		{Seq: 5, Reads: [][]byte{[]byte("b")}},                                                // 4 reader b (read-read free)
		{Seq: 6, Writes: []KV{{Key: []byte("b")}}},                                            // 5 WAR after readers 3,4
		{Seq: 7, Reads: [][]byte{[]byte("c"), []byte("a")}, Writes: []KV{{Key: []byte("d")}}}, // 6 mixed
	}
	g := BuildGraph(recs)
	if g.N != 7 {
		t.Fatalf("N = %d, want 7", g.N)
	}
	wantEdges := [][2]int{
		{0, 1}, // RAW a
		{0, 2}, // WAW a
		{1, 2}, // reader 1 -> writer 2 (WAR)
		{3, 5}, // reader b -> writer b
		{4, 5},
		{2, 6}, // writer a -> mixed txn reading a
	}
	got := map[[2]int]bool{}
	for pred, succs := range g.Succ {
		for _, cur := range succs {
			got[[2]int{pred, cur}] = true
			if pred >= cur {
				t.Fatalf("edge %d->%d violates sequence order", pred, cur)
			}
		}
	}
	if len(got) != g.EdgeCount() {
		t.Fatalf("edge accounting mismatch: map %d vs EdgeCount %d", len(got), g.EdgeCount())
	}
	for _, e := range wantEdges {
		if !got[e] {
			t.Fatalf("missing edge %d->%d", e[0], e[1])
		}
	}
	if got[[2]int{3, 4}] {
		t.Fatal("read-read pair must not create an edge")
	}
	// Indegree/topology sanity: node 6 has exactly one distinct predecessor
	// even though it reads two keys, one of which is untouched until now.
	if g.Indeg[6] != 1 {
		t.Fatalf("indeg[6] = %d, want 1", g.Indeg[6])
	}
}

// TestEdgeCommitOrder verifies the core safety property under concurrency:
// whenever two transactions conflict (share a key with at least one writer),
// the lower sequence number commits before the higher one.
func TestEdgeCommitOrder(t *testing.T) {
	for _, workers := range []int{1, 2, 4, 8} {
		recs := makeWorkload(2000, 40, 3)
		store := NewStore()
		sched := NewScheduler(store, workers)

		var mu sync.Mutex
		committed := make([]uint64, 0, len(recs))
		sched.OnCommit = func(seq uint64) {
			mu.Lock()
			committed = append(committed, seq)
			mu.Unlock()
		}
		st := sched.Execute(recs)
		if st.Transactions != len(recs) {
			t.Fatalf("workers=%d executed %d, want %d", workers, st.Transactions, len(recs))
		}

		// Build the conflict set independently from the records.
		g := BuildGraph(recs)
		commitPos := make(map[uint64]int, len(committed))
		mu.Lock()
		for i, seq := range committed {
			commitPos[seq] = i
		}
		mu.Unlock()
		for pred, succs := range g.Succ {
			for _, cur := range succs {
				pi, ok1 := commitPos[recs[pred].Seq]
				ci, ok2 := commitPos[recs[cur].Seq]
				if !ok1 || !ok2 {
					t.Fatalf("workers=%d: edge endpoint not committed", workers)
				}
				if pi >= ci {
					t.Fatalf("workers=%d: edge %d->%d committed out of order (pos %d vs %d)",
						workers, recs[pred].Seq, recs[cur].Seq, pi, ci)
				}
			}
		}
	}
}

// TestConcurrentExecutionRace is the -race stress workload: many overlapping
// transactions run on multiple workers while a reader snapshots the store.
func TestConcurrentExecutionRace(t *testing.T) {
	recs := makeWorkload(8000, 64, 4)
	store := NewStore()
	stop := make(chan struct{})
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			select {
			case <-stop:
				return
			default:
				_ = store.Snapshot()
				_, _ = store.Get([]byte("k0007"))
			}
		}
	}()
	st := NewScheduler(store, 8).Execute(recs)
	close(stop)
	wg.Wait()
	if st.Transactions != len(recs) {
		t.Fatalf("executed %d, want %d", st.Transactions, len(recs))
	}
	if store.Len() == 0 {
		t.Fatal("store empty after write workload")
	}
}

// TestReplayByteIdentical runs the full live path, then replays the same log
// repeatedly with different worker counts and asserts byte-identical
// snapshots matching the live state, including store values at key level.
func TestReplayByteIdentical(t *testing.T) {
	l, path := newTestLog(t, false)
	recs := makeWorkload(5000, 96, 5)
	seqed, err := l.AppendBatch(recs)
	if err != nil {
		t.Fatal(err)
	}
	live := NewStore()
	liveStats := NewScheduler(live, 8).Execute(seqed)
	liveSnap := live.Snapshot()
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	snap, err := VerifyReplay(path, 4, []int{1, 2, 4, 16}, liveSnap)
	if err != nil {
		t.Fatalf("VerifyReplay: %v", err)
	}
	if !bytes.Equal(snap, liveSnap) {
		t.Fatal("replay snapshot differs from live state")
	}

	// Replay-derived store must expose identical key values.
	replayed, _, repStats, err := Replay(path, 3)
	if err != nil {
		t.Fatal(err)
	}
	if replayed.Len() != live.Len() || repStats.Transactions != liveStats.Transactions {
		t.Fatal("replay/live size mismatch")
	}
	for _, r := range seqed {
		for _, w := range r.Writes {
			got, ok := replayed.Get(w.Key)
			if !ok {
				t.Fatalf("replayed store missing key %q", w.Key)
			}
			want, _ := live.Get(w.Key)
			if !bytes.Equal(got, want) {
				t.Fatalf("key %q value diverged", w.Key)
			}
		}
	}
	if replayed.Digest() != live.Digest() {
		t.Fatal("digests differ despite equal snapshots")
	}
}

// TestIndependentNodesReplaySameLog copies one log to independent locations
// (simulating separate nodes starting from the same log origin) and verifies
// every node converges to byte-identical state.
func TestIndependentNodesReplaySameLog(t *testing.T) {
	l, path := newTestLog(t, false)
	if _, err := l.AppendBatch(makeWorkload(3000, 72, 6)); err != nil {
		t.Fatal(err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}

	var reference []byte
	for node := 0; node < 5; node++ {
		nodeLog := filepath.Join(t.TempDir(), fmt.Sprintf("node%d.log", node))
		if err := os.WriteFile(nodeLog, raw, 0o600); err != nil {
			t.Fatal(err)
		}
		_, snap, _, err := Replay(nodeLog, 1+(node*3)%12)
		if err != nil {
			t.Fatalf("node %d replay: %v", node, err)
		}
		if reference == nil {
			reference = snap
			continue
		}
		if !bytes.Equal(reference, snap) {
			t.Fatalf("node %d diverged from node 0", node)
		}
	}
}

// TestEmptyAndReadOnly covers zero-write batches and a log containing only
// read-only transactions: snapshots must stay empty and replay must succeed.
func TestEmptyAndReadOnly(t *testing.T) {
	l, path := newTestLog(t, false)
	if _, err := l.AppendBatch(nil); err != nil {
		t.Fatal(err)
	}
	ro := []Record{
		{Seq: 1, Reads: [][]byte{[]byte("a")}},
		{Seq: 2, Reads: [][]byte{[]byte("b"), []byte("a")}},
	}
	if _, err := l.AppendBatch(ro); err != nil {
		t.Fatal(err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}
	store, snap, st, err := Replay(path, 4)
	if err != nil {
		t.Fatal(err)
	}
	if store.Len() != 0 || len(snap) != 4 || st.Transactions != 2 || st.ReadOnly != 2 {
		t.Fatalf("unexpected empty/readonly result: len=%d snapLen=%d stats=%+v", store.Len(), len(snap), st)
	}
	if st.Edges != 0 {
		t.Fatalf("read-only batch produced %d edges", st.Edges)
	}
}

// TestDAGNoCycle runs a dense overlapping workload many times; edges always
// point forward in sequence order, so a cycle is impossible by construction.
func TestDAGNoCycle(t *testing.T) {
	for iter := 0; iter < 50; iter++ {
		recs := makeWorkload(500, 24, iter)
		g := BuildGraph(recs)
		indeg := append([]int(nil), g.Indeg...)
		var ready []int
		for i, d := range indeg {
			if d == 0 {
				ready = append(ready, i)
			}
		}
		visited := 0
		for len(ready) > 0 {
			node := ready[len(ready)-1]
			ready = ready[:len(ready)-1]
			visited++
			for _, nxt := range g.Succ[node] {
				indeg[nxt]--
				if indeg[nxt] == 0 {
					ready = append(ready, nxt)
				}
			}
		}
		if visited != g.N {
			t.Fatalf("iter %d: graph has a cycle, only %d/%d nodes scheduled", iter, visited, g.N)
		}
	}
}

// makeWorkload builds n deterministic transactions over keyCount keys. The
// generator is pure arithmetic (no RNG/time), so every test process builds the
// identical input. Writes carry deterministic values embedding the seq.
func makeWorkload(n, keyCount, salt int) []Record {
	recs := make([]Record, n)
	for i := 0; i < n; i++ {
		base := (i*7 + salt*13) % keyCount
		span := 1 + (i+salt)%3
		rec := Record{Seq: uint64(i + 1)}
		for k := 0; k < span; k++ {
			key := []byte(fmt.Sprintf("k%04d", (base+k)%keyCount))
			if (i+k)%2 == 0 {
				rec.Writes = append(rec.Writes, KV{
					Key:   key,
					Value: []byte(fmt.Sprintf("v%06d-s%d", i+1, salt)),
				})
			} else {
				rec.Reads = append(rec.Reads, key)
			}
		}
		recs[i] = rec
	}
	return recs
}

// TestLogAppendAndReadRoundTrips dense sequence assignment, framing, CRC and
// deep-copy immutability, including reopening an existing log.
func TestLogAppendAndReadRoundTrip(t *testing.T) {
	l, path := newTestLog(t, false)
	batch := makeWorkload(300, 16, 1)
	if _, err := l.AppendBatch(batch); err != nil {
		t.Fatalf("AppendBatch: %v", err)
	}
	if l.Len() != 300 || l.NextSeq() != 301 {
		t.Fatalf("counter state Len=%d Next=%d", l.Len(), l.NextSeq())
	}

	// Mutating the caller's slice must not affect the durable log.
	batch[0].Writes[0].Value[0] = 'X'
	batch[0].Seq = 999999

	more, err := l.Append([][]byte{[]byte("k0001")}, []KV{{Key: []byte("k0002"), Value: []byte("tail")}})
	if err != nil {
		t.Fatalf("Append: %v", err)
	}
	if more.Seq != 301 {
		t.Fatalf("single append seq = %d, want 301", more.Seq)
	}
	if err := l.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	got, err := ReadAll(path)
	if err != nil {
		t.Fatalf("ReadAll: %v", err)
	}
	if len(got) != 301 {
		t.Fatalf("read %d records, want 301", len(got))
	}
	want := makeWorkload(300, 16, 1)
	for i := range want {
		if !recordsEqual(got[i], want[i]) {
			t.Fatalf("record %d changed after caller mutation/round trip", i+1)
		}
	}

	// Reopen: sequence must continue without gaps.
	l2, err := OpenLog(path, WithSync(false))
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	if l2.NextSeq() != 302 {
		t.Fatalf("reopened NextSeq = %d, want 302", l2.NextSeq())
	}
	if err := l2.Close(); err != nil {
		t.Fatalf("close reopen: %v", err)
	}
}

func recordsEqual(a, b Record) bool {
	if a.Seq != b.Seq || len(a.Reads) != len(b.Reads) || len(a.Writes) != len(b.Writes) {
		return false
	}
	for i := range a.Reads {
		if !bytes.Equal(a.Reads[i], b.Reads[i]) {
			return false
		}
	}
	for i := range a.Writes {
		if !bytes.Equal(a.Writes[i].Key, b.Writes[i].Key) || !bytes.Equal(a.Writes[i].Value, b.Writes[i].Value) {
			return false
		}
	}
	return true
}

// TestTornTailAndCorruption models a crash during a write: the intact prefix
// is recoverable and signalled with ErrTruncated, while a flipped CRC byte is
// a hard error rather than a silent fork.
func TestTornTailAndCorruption(t *testing.T) {
	l, path := newTestLog(t, false)
	if _, err := l.AppendBatch(makeWorkload(100, 8, 2)); err != nil {
		t.Fatalf("AppendBatch: %v", err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	good, err := ReadAll(path)
	if err != nil {
		t.Fatalf("ReadAll good log: %v", err)
	}
	if len(good) != 100 {
		t.Fatalf("want 100 records, got %d", len(good))
	}

	// Torn tail: append partial garbage bytes directly.
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write([]byte{0x05, 0x00, 0x00, 0x00, 0xff}); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	recs, err := ReadAll(path)
	if err != ErrTruncated {
		t.Fatalf("want ErrTruncated, got %v", err)
	}
	if len(recs) != 100 {
		t.Fatalf("torn prefix length = %d, want 100", len(recs))
	}

	// Corrupt a payload byte of an intact frame: CRC must reject it.
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	raw[len(logMagic)+10] ^= 0xFF
	corrupt := filepath.Join(t.TempDir(), "corrupt.log")
	if err := os.WriteFile(corrupt, raw, 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := ReadAll(corrupt); err == nil {
		t.Fatal("CRC corruption was not detected")
	}
}

// TestConcurrentAppendersDenseSeq hammers AppendBatch from many goroutines and
// checks the persisted seqs stay dense, unique and gap-free under -race.
func TestConcurrentAppendersDenseSeq(t *testing.T) {
	l, path := newTestLog(t, false)
	const goroutines, perG = 16, 200
	var wg sync.WaitGroup
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < perG; i++ {
				batch := []Record{{
					Reads:  [][]byte{[]byte(fmt.Sprintf("k%04d", (id+i)%32))},
					Writes: []KV{{Key: []byte(fmt.Sprintf("k%04d", (id*3+i)%32)), Value: []byte("x")}},
				}}
				if _, err := l.AppendBatch(batch); err != nil {
					t.Errorf("AppendBatch: %v", err)
					return
				}
			}
		}(g)
	}
	wg.Wait()
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}
	recs, err := ReadAll(path)
	if err != nil {
		t.Fatalf("ReadAll: %v", err)
	}
	if len(recs) != goroutines*perG {
		t.Fatalf("records = %d, want %d", len(recs), goroutines*perG)
	}
	seen := make(map[uint64]bool, len(recs))
	for i, r := range recs {
		if r.Seq != uint64(i+1) {
			t.Fatalf("seq gap at index %d: got %d", i, r.Seq)
		}
		if seen[r.Seq] {
			t.Fatalf("duplicate seq %d", r.Seq)
		}
		seen[r.Seq] = true
	}
}
