package segstore

import (
	"bytes"
	"errors"
	"io"
	"math/rand"
	"os"
	"path/filepath"
	"sync/atomic"
	"testing"
	"time"
)

// crashOnce returns a hook that fires once with ErrSimulatedCrash and is
// inert afterwards, simulating a hard crash at a durability boundary.
func crashOnce(fired *atomic.Bool) func() error {
	return func() error {
		if fired.CompareAndSwap(false, true) {
			return ErrSimulatedCrash
		}
		return nil
	}
}

// assertHealthyStore reopens root, runs Audit and verifies no temp files
// remain anywhere the store owns.
func assertHealthyStore(t *testing.T, root string) *Manager {
	t.Helper()
	m := reopen(t, root, Options{SweepInterval: 10 * time.Millisecond})
	if err := m.Audit(); err != nil {
		t.Fatalf("audit after recovery: %v", err)
	}
	assertNoResidue(t, root)
	return m
}

func TestCrashDuringCreateStages(t *testing.T) {
	stages := []struct {
		name  string
		hooks func(fired *atomic.Bool) FaultHooks
	}{
		{"hotlog-create", func(f *atomic.Bool) FaultHooks {
			return FaultHooks{HotLogCreate: crashOnce(f)}
		}},
		{"data-fsync", func(f *atomic.Bool) FaultHooks {
			return FaultHooks{DataTempFsync: crashOnce(f)}
		}},
		{"data-rename", func(f *atomic.Bool) FaultHooks {
			return FaultHooks{DataRename: crashOnce(f)}
		}},
		{"manifest-fsync", func(f *atomic.Bool) FaultHooks {
			return FaultHooks{ManifestTempFsync: func(uint64) error { return crashOnce(f)() }}
		}},
		{"current-fsync", func(f *atomic.Bool) FaultHooks {
			return FaultHooks{CurrentTempFsync: func(uint64) error { return crashOnce(f)() }}
		}},
	}

	for _, st := range stages {
		t.Run(st.name, func(t *testing.T) {
			root := testRoot(t)
			var fired atomic.Bool
			m, err := Open(root, Options{Hooks: st.hooks(&fired), SweepInterval: time.Hour})
			if err != nil {
				t.Fatal(err)
			}
			_, err = m.CreateSegment("a", bytes.NewReader(payload("a", 200)))
			if !errors.Is(err, ErrSimulatedCrash) {
				t.Fatalf("want simulated crash, got %v", err)
			}
			if err := m.hot.close(); err != nil { // emulate process death
				t.Fatal(err)
			}

			// Recovery: either the segment completed durably or no trace
			// remains; no temp residue, no dangling manifest reference.
			m2 := assertHealthyStore(t, root)
			defer m2.Close()
			if dataFileExists(root, "a") {
				assertManifestIDs(t, m2, []string{"a"})
				view, err := m2.AcquireView()
				if err != nil {
					t.Fatal(err)
				}
				h, err := view.Open("a")
				if err != nil {
					t.Fatal(err)
				}
				got, _ := io.ReadAll(h.File())
				h.Close()
				view.Close()
				if !bytes.Equal(got, payload("a", 200)) {
					t.Fatal("adopted payload mismatch")
				}
			} else {
				assertManifestIDs(t, m2, nil)
				// The id must be reusable after a failed attempt.
				createSeg(t, m2, "a")
				if err := m2.Audit(); err != nil {
					t.Fatal(err)
				}
			}
		})
	}
}

func TestCrashDuringEvictNeverLosesManifestData(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{SweepInterval: time.Hour})
	pA := createSeg(t, m, "a")
	createSeg(t, m, "b")
	m.Close()

	stages := []struct {
		name  string
		hooks FaultHooks
	}{
		{"hotlog-evict", FaultHooks{HotLogEvict: func() error { return ErrSimulatedCrash }}},
		{"manifest-fsync", FaultHooks{ManifestTempFsync: func(uint64) error { return ErrSimulatedCrash }}},
		{"current-fsync", FaultHooks{CurrentTempFsync: func(uint64) error { return ErrSimulatedCrash }}},
	}
	for _, st := range stages {
		t.Run(st.name, func(t *testing.T) {
			dir := filepath.Join(filepath.Dir(root), "evict-"+st.name)
			if err := os.Mkdir(dir, 0o700); err != nil {
				t.Fatal(err)
			}
			t.Cleanup(func() { os.RemoveAll(dir) })
			copyTree(t, root, dir)

			mm, err := Open(dir, Options{Hooks: st.hooks, SweepInterval: time.Hour})
			if err != nil {
				t.Fatal(err)
			}
			err = mm.EvictSegment("a")
			if !errors.Is(err, ErrSimulatedCrash) {
				t.Fatalf("want crash, got %v", err)
			}
			_ = mm.hot.close()

			rec := assertHealthyStore(t, dir)
			defer rec.Close()
			// Segment a is either still live or fully gone; it must never
			// be referenced while missing.
			if dataFileExists(dir, "a") {
				assertManifestIDs(t, rec, []string{"a", "b"})
				view, _ := rec.AcquireView()
				h, err := view.Open("a")
				if err != nil {
					t.Fatal(err)
				}
				got, _ := io.ReadAll(h.File())
				h.Close()
				view.Close()
				if !bytes.Equal(got, pA) {
					t.Fatal("recovered payload mismatch")
				}
			} else {
				assertManifestIDs(t, rec, []string{"b"})
			}
		})
	}
}

func TestCrashDuringSweepReclaimsSafely(t *testing.T) {
	root := testRoot(t)
	var fired atomic.Bool
	m := reopen(t, root, Options{
		SweepInterval: time.Hour,
		Hooks: FaultHooks{SweepBeforeUnlink: func(string) error {
			if fired.CompareAndSwap(false, true) {
				return ErrSimulatedCrash
			}
			return nil
		}},
	})
	createSeg(t, m, "a")
	createSeg(t, m, "b")
	if err := m.EvictSegment("a"); err != nil {
		t.Fatal(err)
	}
	if _, err := m.SweepNow(); !errors.Is(err, ErrSimulatedCrash) {
		t.Fatalf("want crash, got %v", err)
	}
	_ = m.hot.close()

	// On reopen the evicted file is protected by neither manifest nor the
	// hot-log live set and must be reclaimed exactly once.
	m2 := assertHealthyStore(t, root)
	defer m2.Close()
	if dataFileExists(root, "a") {
		t.Fatal("evicted file survived recovery")
	}
	assertManifestIDs(t, m2, []string{"b"})
	files, err := listOwnedFiles(root)
	if err != nil {
		t.Fatal(err)
	}
	if len(files) != 1 || files[0] != segmentDataName("b") {
		t.Fatalf("unexpected files: %v", files)
	}
}

func TestTornManifestFallsBackToVersion(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{})
	createSeg(t, m, "a")
	createSeg(t, m, "b")
	m.Close()

	// Corrupt the CURRENT target's bytes to emulate a torn manifest.
	curRaw, err := os.ReadFile(filepath.Join(root, manifestDirName, currentName))
	if err != nil {
		t.Fatal(err)
	}
	target := string(bytes.TrimSpace(curRaw))
	path := filepath.Join(root, manifestDirName, target)
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	raw[len(raw)-1] ^= 0xFF
	if err := os.WriteFile(path, raw, 0o600); err != nil {
		t.Fatal(err)
	}

	m2 := assertHealthyStore(t, root)
	defer m2.Close()
	assertManifestIDs(t, m2, []string{"a", "b"})
}

func TestTornHotLogTailIsIgnored(t *testing.T) {
	root := testRoot(t)
	m := reopen(t, root, Options{})
	createSeg(t, m, "a")
	m.Close()

	logPath := filepath.Join(root, hotLogName)
	f, err := os.OpenFile(logPath, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	// Garbage that looks like the start of a torn frame.
	if _, err := f.Write([]byte{0x48, 0x4c, 0x4f, 0x47, 0x00, 0x00}); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	m2 := assertHealthyStore(t, root)
	defer m2.Close()
	assertManifestIDs(t, m2, []string{"a"})
}

func TestRepeatedRandomFaultInjection(t *testing.T) {
	root := testRoot(t)
	rng := rand.New(rand.NewSource(20261209))

	// Random faults are enabled only for the churn phase; the final clean
	// phase runs without injection so all intended state converges.
	var injecting atomic.Bool
	injecting.Store(true)

	randHook := func() error {
		if !injecting.Load() {
			return nil
		}
		if rng.Intn(100) < 18 {
			if rng.Intn(2) == 0 {
				return ErrSimulatedCrash
			}
			return errors.New("injected io error")
		}
		return nil
	}
	hooks := FaultHooks{
		HotLogCreate:      randHook,
		DataTempFsync:     randHook,
		DataRename:        randHook,
		HotLogEvict:       randHook,
		ManifestTempFsync: func(uint64) error { return randHook() },
		CurrentTempFsync:  func(uint64) error { return randHook() },
	}

	ids := idList(24)
	// expected is the ground truth reconstructed after every round from a
	// clean reopen: crash-returning operations may still have committed.
	expected := make(map[string]bool)
	payloads := make(map[string][]byte)

	for round := 0; round < 40; round++ {
		injecting.Store(false) // reconciliation/adoption commits must run clean
		m, err := Open(root, Options{Hooks: hooks, SweepInterval: 5 * time.Millisecond})
		if err != nil {
			t.Fatalf("round %d open: %v", round, err)
		}
		injecting.Store(true)
		ops := 3 + rng.Intn(6)
		for op := 0; op < ops; op++ {
			id := ids[rng.Intn(len(ids))]
			if rng.Intn(2) == 0 {
				p := payload(id, 256) // deterministic per id across retries
				_, _ = m.CreateSegment(id, bytes.NewReader(p))
				payloads[id] = p
			} else if err := m.EvictSegment(id); err == nil {
				delete(payloads, id)
			}
		}
		injecting.Store(false)
		_ = m.hot.close() // emulate abrupt stop between rounds

		// Ground truth: what a clean recovery actually exposes.
		check, err := Open(root, Options{SweepInterval: time.Hour})
		if err != nil {
			t.Fatalf("round %d recovery open: %v", round, err)
		}
		expected = make(map[string]bool)
		for _, e := range check.manifest.Segments {
			expected[e.ID] = true
		}
		if err := check.Audit(); err != nil {
			t.Fatalf("round %d audit: %v", round, err)
		}
		if _, err := check.SweepNow(); err != nil {
			t.Fatalf("round %d sweep: %v", round, err)
		}
		check.Close()
	}

	// Clean convergence phase.
	injecting.Store(false)
	m := assertHealthyStore(t, root)
	waitSweep(t, m)

	// Zero data loss: every expected segment exists byte-for-byte.
	view, err := m.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	if len(view.Manifest().Segments) != len(expected) {
		t.Fatalf("survivors %d, expected %d", len(view.Manifest().Segments), len(expected))
	}
	for id := range expected {
		h, err := view.Open(id)
		if err != nil {
			t.Fatalf("missing expected segment %s: %v", id, err)
		}
		got, _ := io.ReadAll(h.File())
		h.Close()
		want, ok := payloads[id]
		if !ok {
			t.Fatalf("no payload record for expected segment %s", id)
		}
		if !bytes.Equal(got, want) {
			t.Fatalf("payload drift for %s", id)
		}
	}
	view.Close()

	// Zero residual leakage: exactly the manifest files exist on disk.
	files, err := listOwnedFiles(root)
	if err != nil {
		t.Fatal(err)
	}
	wantFiles := make(map[string]bool, len(expected))
	for id := range expected {
		wantFiles[segmentDataName(id)] = true
	}
	if len(files) != len(wantFiles) {
		t.Fatalf("disk files %v, want %v", files, wantFiles)
	}
	for _, f := range files {
		if !wantFiles[f] {
			t.Fatalf("leaked file %s", f)
		}
	}
	assertNoResidue(t, root)

	// One more clean restart must change nothing.
	m.Close()
	m2 := assertHealthyStore(t, root)
	defer m2.Close()
	if err := m2.Audit(); err != nil {
		t.Fatal(err)
	}
}

func copyTree(t *testing.T, src, dst string) {
	t.Helper()
	paths, err := filepath.Glob(filepath.Join(src, "*"))
	if err != nil {
		t.Fatal(err)
	}
	for _, sp := range paths {
		base := filepath.Base(sp)
		dp := filepath.Join(dst, base)
		info, err := os.Stat(sp)
		if err != nil {
			t.Fatal(err)
		}
		if info.IsDir() {
			if err := os.MkdirAll(dp, info.Mode()); err != nil {
				t.Fatal(err)
			}
			sub, err := os.ReadDir(sp)
			if err != nil {
				t.Fatal(err)
			}
			for _, e := range sub {
				if err := copyFile(filepath.Join(sp, e.Name()), filepath.Join(dp, e.Name()), 0o600); err != nil {
					t.Fatal(err)
				}
			}
		} else if err := copyFile(sp, dp, info.Mode()); err != nil {
			t.Fatal(err)
		}
	}
}
