package vstore

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"sync"
	"testing"
	"time"
)

func TestClockCompareAndMerge(t *testing.T) {
	a := ClockFromMap(map[string]uint64{"n1": 2, "n2": 1})
	b := ClockFromMap(map[string]uint64{"n1": 1, "n2": 1})
	if got := a.Compare(b); got != Dominates {
		t.Fatalf("a vs b = %v, want dominates", got)
	}
	if got := b.Compare(a); got != Dominated {
		t.Fatalf("b vs a = %v, want dominated", got)
	}
	c := ClockFromMap(map[string]uint64{"n1": 1, "n3": 5})
	if got := a.Compare(c); got != Concurrent {
		t.Fatalf("a vs c = %v, want concurrent", got)
	}
	m := a.Copy()
	if !m.Merge(c) {
		t.Fatal("merge reported no change")
	}
	want := ClockFromMap(map[string]uint64{"n1": 2, "n2": 1, "n3": 5})
	if m.Compare(want) != Equal {
		t.Fatalf("merged = %v, want %v", m, want)
	}
	if m.Merge(c) {
		t.Fatal("idempotent merge reported change")
	}
}

func TestConcurrentAdvanceAndMerge(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	const goroutines = 8
	const opsPer = 5000
	const entities = 64

	var wg sync.WaitGroup
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			node := "node-" + strconv.Itoa(g)
			remote := ClockFromMap(map[string]uint64{"shared": uint64(g + 1)})
			for i := 0; i < opsPer; i++ {
				ent := "ent-" + strconv.Itoa(i%entities)
				if i%5 == 4 {
					if _, err := s.Merge(ent, remote); err != nil {
						t.Error(err)
						return
					}
				} else {
					if _, err := s.Advance(ent, node); err != nil {
						t.Error(err)
						return
					}
				}
			}
		}(g)
	}
	wg.Wait()
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	// Reopen and verify every entity's persisted clock matches the
	// deterministic expectation: per-node advance counts plus the max
	// shared merge counter.
	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s2.Close()
	for e := 0; e < entities; e++ {
		ent := "ent-" + strconv.Itoa(e)
		c, ok := s2.Get(ent)
		if !ok {
			t.Fatalf("entity %s missing after restart", ent)
		}
		for g := 0; g < goroutines; g++ {
			node := "node-" + strconv.Itoa(g)
			var want uint64
			for i := 0; i < opsPer; i++ {
				if i%entities == e && i%5 != 4 {
					want++
				}
			}
			if got := c.Get(node); got != want {
				t.Fatalf("%s[%s] = %d, want %d", ent, node, got, want)
			}
		}
		if got := c.Get("shared"); got != goroutines {
			t.Fatalf("%s[shared] = %d, want %d", ent, got, goroutines)
		}
	}
}

func TestMonotonicComponents(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	const goroutines = 4
	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			last := make(map[string]Clock)
			for i := 0; i < 2000; i++ {
				ent := "e" + strconv.Itoa(i%16)
				if _, err := s.Advance(ent, "n"+strconv.Itoa(g)); err != nil {
					errCh <- err
					return
				}
				cur, _ := s.Get(ent)
				if prev, ok := last[ent]; ok {
					for _, n := range prev.Nodes() {
						if cur.Get(n) < prev.Get(n) {
							errCh <- fmt.Errorf("component %s of %s regressed: %d -> %d",
								n, ent, prev.Get(n), cur.Get(n))
							return
						}
					}
				}
				last[ent] = cur
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}
}

func TestConflictDetectionPersistenceAndResolve(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Advance("doc", "a"); err != nil {
		t.Fatal(err)
	}
	// Remote snapshot concurrent with local {a:1}.
	res, err := s.Merge("doc", ClockFromMap(map[string]uint64{"b": 1}))
	if err != nil {
		t.Fatal(err)
	}
	if res.Relation != Concurrent || res.Conflict == nil {
		t.Fatalf("expected concurrent conflict, got %+v", res)
	}
	id := res.Conflict.ID
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	// Conflict mark must survive restart.
	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	cs := s2.Conflicts("doc")
	if len(cs) != 1 || cs[0].ID != id {
		t.Fatalf("conflicts after restart = %+v, want id %d", cs, id)
	}
	if cs[0].Local.Compare(ClockFromMap(map[string]uint64{"a": 1})) != Equal {
		t.Fatalf("conflict local = %v", cs[0].Local)
	}

	// A resolution that does not dominate both sides must be rejected.
	bad := ClockFromMap(map[string]uint64{"a": 1})
	if err := s2.Resolve("doc", id, bad); err != ErrNotCausal {
		t.Fatalf("resolve with non-causal clock: err = %v", err)
	}
	good := ClockFromMap(map[string]uint64{"a": 1, "b": 1})
	if err := s2.Resolve("doc", id, good); err != nil {
		t.Fatal(err)
	}
	if err := s2.Close(); err != nil {
		t.Fatal(err)
	}

	s3, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s3.Close()
	if cs := s3.Conflicts("doc"); len(cs) != 0 {
		t.Fatalf("conflicts after resolve+restart = %+v", cs)
	}
	c, _ := s3.Get("doc")
	if c.Compare(good) != Equal {
		t.Fatalf("clock after resolve = %v, want %v", c, good)
	}
}

func TestTornTailTruncation(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, WithSyncEveryWrite(true))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 100; i++ {
		if _, err := s.Advance("e", "n"); err != nil {
			t.Fatal(err)
		}
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	// Simulate a power-loss torn write: half a header plus garbage payload.
	path := filepath.Join(dir, walFileName)
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write([]byte{0x40, 0x00, 0x00, 0x00, 0xde, 0xad}); err != nil {
		t.Fatal(err)
	}
	f.Close()

	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	c, ok := s2.Get("e")
	if !ok || c.Get("n") != 100 {
		t.Fatalf("after torn tail: clock = %v ok=%v, want n=100", c, ok)
	}
	// Store must remain fully usable after truncation.
	if _, err := s2.Advance("e", "n"); err != nil {
		t.Fatal(err)
	}
	if err := s2.Close(); err != nil {
		t.Fatal(err)
	}
	s3, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s3.Close()
	c, _ = s3.Get("e")
	if c.Get("n") != 101 {
		t.Fatalf("final clock = %v, want n=101", c)
	}
}

func TestCorruptPayloadTruncation(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, WithSyncEveryWrite(true))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 10; i++ {
		if _, err := s.Advance("e", "n"); err != nil {
			t.Fatal(err)
		}
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	// Flip a byte inside the last record's payload: CRC must reject it.
	path := filepath.Join(dir, walFileName)
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	st, _ := f.Stat()
	if _, err := f.WriteAt([]byte{0xff}, st.Size()-1); err != nil {
		t.Fatal(err)
	}
	f.Close()

	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s2.Close()
	c, _ := s2.Get("e")
	if got := c.Get("n"); got != 9 {
		t.Fatalf("clock = %d, want 9 (corrupt record discarded)", got)
	}
}

// TestCrashRecoveryKill simulates kill -9: the child process writes with
// SyncEveryWrite and exits abruptly without Close. The parent then verifies
// that every acknowledged operation is recovered exactly.
func TestCrashRecoveryKill(t *testing.T) {
	if os.Getenv("VSTORE_CRASH_CHILD") == "1" {
		dir := os.Getenv("VSTORE_CRASH_DIR")
		s, err := Open(dir, WithSyncEveryWrite(true))
		if err != nil {
			os.Exit(2)
		}
		for i := 0; i < 500; i++ {
			ent := "ent-" + strconv.Itoa(i%25)
			node := "n" + strconv.Itoa(i%4)
			if _, err := s.Advance(ent, node); err != nil {
				os.Exit(3)
			}
			if i%7 == 0 {
				remote := ClockFromMap(map[string]uint64{"r": uint64(i%13 + 1)})
				if _, err := s.Merge(ent, remote); err != nil {
					os.Exit(4)
				}
			}
		}
		// Abrupt exit: no Close, no cleanup — like kill -9.
		os.Exit(0)
	}

	dir := t.TempDir()
	cmd := exec.Command(os.Args[0], "-test.run=TestCrashRecoveryKill", "-test.count=1")
	cmd.Env = append(os.Environ(),
		"VSTORE_CRASH_CHILD=1", "VSTORE_CRASH_DIR="+dir)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("child failed: %v\n%s", err, out)
	}

	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	for e := 0; e < 25; e++ {
		ent := "ent-" + strconv.Itoa(e)
		c, ok := s.Get(ent)
		if !ok {
			t.Fatalf("entity %s lost after crash", ent)
		}
		for n := 0; n < 4; n++ {
			node := "n" + strconv.Itoa(n)
			var want uint64
			for i := 0; i < 500; i++ {
				if i%25 == e && i%4 == n {
					want++
				}
			}
			if got := c.Get(node); got != want {
				t.Fatalf("%s[%s] = %d, want %d", ent, node, got, want)
			}
		}
		var wantR uint64
		for i := 0; i < 500; i++ {
			if i%25 == e && i%7 == 0 && uint64(i%13+1) > wantR {
				wantR = uint64(i%13 + 1)
			}
		}
		if got := c.Get("r"); got != wantR {
			t.Fatalf("%s[r] = %d, want %d", ent, got, wantR)
		}
	}
}

func TestSeqMonotonicAcrossRestart(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, WithSyncEveryWrite(true))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 10; i++ {
		s.Advance("e", "n")
	}
	seq := s.Seq()
	s.Close()

	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s2.Close()
	if got := s2.Seq(); got != seq {
		t.Fatalf("seq after restart = %d, want %d", got, seq)
	}
}

func TestOpenTwiceFails(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	if _, err := Open(dir); err == nil {
		t.Fatal("second Open on same directory succeeded, want lock error")
	}
}

func TestGroupCommitSyncBarrier(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, WithFlushInterval(time.Hour)) // flusher effectively off
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 50; i++ {
		if _, err := s.Advance("e", "n"); err != nil {
			t.Fatal(err)
		}
	}
	if err := s.Sync(); err != nil {
		t.Fatal(err)
	}
	s.Close()

	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer s2.Close()
	c, _ := s2.Get("e")
	if got := c.Get("n"); got != 50 {
		t.Fatalf("clock = %d, want 50", got)
	}
}
