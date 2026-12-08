package segstore

import (
	"bytes"
	"errors"
	"io"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

func TestCreateAndReadback(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{})
	defer m.Close()

	p := createSeg(t, m, "alpha")
	if err := m.Audit(); err != nil {
		t.Fatal(err)
	}
	view, err := m.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	defer view.Close()
	h, err := view.Open("alpha")
	if err != nil {
		t.Fatal(err)
	}
	got, err := io.ReadAll(h.File())
	h.Close()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(got, p) {
		t.Fatal("readback mismatch")
	}
}

func TestEvictSweepDeletesFile(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{SweepInterval: time.Hour})
	defer m.Close()

	createSeg(t, m, "a")
	createSeg(t, m, "b")
	if err := m.EvictSegment("a"); err != nil {
		t.Fatal(err)
	}
	// Manifest commit barrier: eviction is durable, but the file must
	// still exist until the sweeper runs.
	if !dataFileExists(root, "a") {
		t.Fatal("file removed before sweep")
	}
	assertManifestIDs(t, m, []string{"b"})
	waitSweep(t, m)
	if dataFileExists(root, "a") {
		t.Fatal("file not removed after sweep")
	}
	if !dataFileExists(root, "b") {
		t.Fatal("surviving file missing")
	}
	if err := m.Audit(); err != nil {
		t.Fatal(err)
	}
}

func TestActiveViewBarrierDelaysErasure(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{SweepInterval: 10 * time.Millisecond})
	defer m.Close()

	createSeg(t, m, "a")
	view, err := m.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	h, err := view.Open("a")
	if err != nil {
		t.Fatal(err)
	}
	if err := m.EvictSegment("a"); err != nil {
		t.Fatal(err)
	}
	// Give the background sweeper repeated chances; the pin must hold.
	for i := 0; i < 20; i++ {
		if _, err := m.SweepNow(); err != nil {
			t.Fatal(err)
		}
		if !dataFileExists(root, "a") {
			t.Fatal("pinned file was erased")
		}
		time.Sleep(5 * time.Millisecond)
	}
	// Read through the still-open handle while logically evicted.
	if _, err := h.File().Seek(0, io.SeekStart); err != nil {
		t.Fatal(err)
	}
	if _, err := io.ReadAll(h.File()); err != nil {
		t.Fatalf("pinned read failed: %v", err)
	}
	h.Close()
	view.Close()

	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if !dataFileExists(root, "a") {
			break
		}
		time.Sleep(5 * time.Millisecond)
	}
	if dataFileExists(root, "a") {
		t.Fatal("file not erased after pins released")
	}
}

func TestRestartKeepsManifestFilesAndCleansOrphans(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{})

	pA := createSeg(t, m, "a")
	createSeg(t, m, "b")

	// A half-finished temp file (simulating a crash during data write).
	if err := os.WriteFile(filepath.Join(root, "seg-orphan.tmp.99.1"), []byte("partial"), 0o600); err != nil {
		t.Fatal(err)
	}
	// A fully named but unreferenced data file (crash between rename and
	// manifest commit, with the hot log later containing an evict).
	if err := os.WriteFile(filepath.Join(root, segmentDataName("ghost")), []byte("ghost"), 0o600); err != nil {
		t.Fatal(err)
	}
	m.Close()

	m2 := reopen(t, root, Options{})
	defer m2.Close()

	if dataFileExists(root, "orphan") {
		t.Fatal("temp file not reclaimed")
	}
	if dataFileExists(root, "ghost") {
		t.Fatal("orphan data file not reclaimed")
	}
	if !dataFileExists(root, "a") || !dataFileExists(root, "b") {
		t.Fatal("manifest-referenced file lost on restart")
	}
	if err := m2.Audit(); err != nil {
		t.Fatal(err)
	}
	assertManifestIDs(t, m2, []string{"a", "b"})

	view, err := m2.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	defer view.Close()
	h, err := view.Open("a")
	if err != nil {
		t.Fatal(err)
	}
	got, _ := io.ReadAll(h.File())
	h.Close()
	if !bytes.Equal(got, pA) {
		t.Fatal("payload corrupted across restart")
	}
}

func TestReopenIsIdempotentAndNoTempResidue(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{})
	for _, id := range idList(5) {
		createSeg(t, m, id)
	}
	m.Close()

	for i := 0; i < 3; i++ {
		r := reopen(t, root, Options{})
		if err := r.Audit(); err != nil {
			t.Fatalf("reopen %d: %v", i, err)
		}
		assertNoResidue(t, root)
		r.Close()
	}
}

func TestMissingProtectedFileFailsReopen(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{})
	createSeg(t, m, "a")
	m.Close()

	if err := os.Remove(filepath.Join(root, segmentDataName("a"))); err != nil {
		t.Fatal(err)
	}
	if _, err := Open(root, Options{}); !errors.Is(err, ErrReferencedMissing) {
		t.Fatalf("want ErrReferencedMissing, got %v", err)
	}
}

func TestDuplicateAndUnknownIDs(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{})
	defer m.Close()

	createSeg(t, m, "a")
	if _, err := m.CreateSegment("a", bytes.NewReader(nil)); !errors.Is(err, ErrAlreadyExists) {
		t.Fatalf("want ErrAlreadyExists, got %v", err)
	}
	if err := m.EvictSegment("nope"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("want ErrNotFound, got %v", err)
	}
	for _, bad := range []string{"", ".", "..", "x/y", `x\y`} {
		if _, err := m.CreateSegment(bad, bytes.NewReader(nil)); !errors.Is(err, ErrInvalidID) {
			t.Fatalf("id %q: want ErrInvalidID, got %v", bad, err)
		}
	}
	// A failed duplicate create must leave no temp residue.
	assertNoResidue(t, root)
}

func TestConcurrentCreateEvictSweep(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{SweepInterval: 5 * time.Millisecond})

	const total = 80
	var creators sync.WaitGroup
	for i := 0; i < total; i++ {
		creators.Add(1)
		go func(i int) {
			defer creators.Done()
			id := idList(total)[i]
			if _, err := m.CreateSegment(id, bytes.NewReader(payload(id, 64+i))); err != nil {
				t.Errorf("create %s: %v", id, err)
				return
			}
			if i%2 == 0 {
				if err := m.EvictSegment(id); err != nil {
					t.Errorf("evict %s: %v", id, err)
				}
			}
		}(i)
	}

	// Concurrent readers on a rolling view.
	stop := make(chan struct{})
	var readers sync.WaitGroup
	readers.Add(1)
	go func() {
		defer readers.Done()
		for {
			select {
			case <-stop:
				return
			default:
				v, err := m.AcquireView()
				if err == nil {
					for _, e := range v.Manifest().Segments {
						h, err := v.Open(e.ID)
						if err == nil {
							_, _ = io.Copy(io.Discard, h.File())
							h.Close()
						}
					}
					v.Close()
				}
				time.Sleep(time.Millisecond)
			}
		}
	}()

	creators.Wait()
	close(stop)
	readers.Wait()

	waitSweep(t, m)
	if err := m.Audit(); err != nil {
		t.Fatal(err)
	}
	assertNoResidue(t, root)

	// All odd-indexed segments survive with exact payloads.
	view, err := m.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	defer view.Close()
	want := make(map[string]bool)
	for i := 1; i < total; i += 2 {
		want[idList(total)[i]] = true
	}
	if len(view.Manifest().Segments) != len(want) {
		t.Fatalf("survivors = %d, want %d", len(view.Manifest().Segments), len(want))
	}
	for id := range want {
		h, err := view.Open(id)
		if err != nil {
			t.Fatalf("open %s: %v", id, err)
		}
		got, _ := io.ReadAll(h.File())
		h.Close()
		if !bytes.Equal(got, payload(id, 64+indexOf(idList(total), id))) {
			t.Fatalf("payload mismatch for %s", id)
		}
	}
	m.Close()

	// Restart must preserve the same survivor set with no leakage.
	m2 := reopen(t, root, Options{})
	defer m2.Close()
	if err := m2.Audit(); err != nil {
		t.Fatal(err)
	}
	assertManifestIDs(t, m2, keys(want))
	assertNoResidue(t, root)
}

func indexOf(ids []string, id string) int {
	for i, v := range ids {
		if v == id {
			return i
		}
	}
	return -1
}

func keys(m map[string]bool) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	return out
}
