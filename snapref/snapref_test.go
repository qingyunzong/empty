package snapref

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

func newTestManager(t *testing.T) *Manager {
	t.Helper()
	dir := filepath.Join(t.TempDir(), "store")
	m, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	t.Cleanup(func() { _ = m.Close() })
	return m
}

func TestBumpMonotoneAndAdvance(t *testing.T) {
	m := newTestManager(t)
	for want := uint64(1); want <= 5; want++ {
		got, err := m.Bump()
		if err != nil || got != want {
			t.Fatalf("Bump = %d, %v; want %d", got, err, want)
		}
	}
	if err := m.Advance(3); !errors.Is(err, ErrStaleVersion) {
		t.Fatalf("stale advance err = %v", err)
	}
	if err := m.Advance(100); err != nil {
		t.Fatalf("Advance: %v", err)
	}
	if m.CurrentVersion() != 100 {
		t.Fatalf("version = %d, want 100", m.CurrentVersion())
	}
}

func TestRegisterReleaseLifecycle(t *testing.T) {
	m := newTestManager(t)
	_, _ = m.Bump()
	_, _ = m.Bump()

	v1, err := m.Register()
	if err != nil {
		t.Fatal(err)
	}
	v2, err := m.Register()
	if err != nil {
		t.Fatal(err)
	}
	if len(m.ActiveViews()) != 2 {
		t.Fatalf("active views = %d", len(m.ActiveViews()))
	}
	if err := v1.Release(); err != nil {
		t.Fatalf("release: %v", err)
	}
	if err := v1.Release(); !errors.Is(err, ErrReleased) {
		t.Fatalf("double release err = %v", err)
	}
	active := m.ActiveViews()
	if len(active) != 1 || active[0].ID != v2.ID() {
		t.Fatalf("unexpected active views: %+v", active)
	}
}

func TestSyncAndReopenConservation(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "store")
	m, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatal(err)
	}

	for i := 0; i < 20; i++ {
		if _, err := m.Bump(); err != nil {
			t.Fatal(err)
		}
	}

	var kept []View
	for i := 0; i < 6; i++ {
		v, err := m.Register()
		if err != nil {
			t.Fatal(err)
		}
		if i%2 == 0 {
			kept = append(kept, v)
		} else if err := v.Release(); err != nil {
			t.Fatal(err)
		}
	}
	if err := m.Sync(); err != nil {
		t.Fatal(err)
	}
	wantVersion := m.CurrentVersion()
	wantViews := map[uint64]uint64{}
	for _, v := range kept {
		wantViews[v.ID()] = v.Version()
	}
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}

	m2, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatal(err)
	}
	defer m2.Close()

	if m2.CurrentVersion() != wantVersion {
		t.Fatalf("version after reopen = %d, want %d", m2.CurrentVersion(), wantVersion)
	}
	got := m2.ActiveViews()
	if len(got) != len(wantViews) {
		t.Fatalf("views after reopen = %d, want %d", len(got), len(wantViews))
	}
	for _, info := range got {
		if wantViews[info.ID] != info.Version {
			t.Fatalf("view %d -> %d, want %d", info.ID, info.Version, wantViews[info.ID])
		}
	}
	next, _ := m2.Bump()
	if next != wantVersion+1 {
		t.Fatalf("post-reopen bump = %d, want %d", next, wantVersion+1)
	}
}

func TestTornJournalTailTruncated(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "store")
	m, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 10; i++ {
		_, _ = m.Bump()
	}
	v, err := m.Register()
	if err != nil {
		t.Fatal(err)
	}
	if err := m.Sync(); err != nil {
		t.Fatal(err)
	}
	wantVersion := m.CurrentVersion()
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}

	jPath := filepath.Join(dir, journalName)
	data, err := os.ReadFile(jPath)
	if err != nil {
		t.Fatal(err)
	}

	// A partial header plus stray bytes: classic SIGKILL half-write tail.
	garbage := []byte{0x53, 0x52, 0x46, 0x31, frameAdvance, 0, 0, 0,
		0xff, 0xff, 0xff, 0xDE, 0xAD, 0xBE, 0xEF}
	if err := os.WriteFile(jPath, append(data, garbage...), 0o644); err != nil {
		t.Fatal(err)
	}

	m2, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatalf("reopen with torn tail: %v", err)
	}
	defer m2.Close()

	if m2.CurrentVersion() != wantVersion {
		t.Fatalf("version = %d, want %d", m2.CurrentVersion(), wantVersion)
	}
	active := m2.ActiveViews()
	if len(active) != 1 || active[0].ID != v.ID() {
		t.Fatalf("views = %+v", active)
	}
	if m2.Stats().TornFrames == 0 {
		t.Fatal("expected torn frame counter > 0")
	}
	info, _ := os.Stat(jPath)
	if info.Size() != int64(len(data)) {
		t.Fatalf("journal size = %d, want %d", info.Size(), len(data))
	}
}

func TestCorruptFrameBodyTruncated(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "store")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	jPath := filepath.Join(dir, journalName)

	// Build four valid advance frames directly, then corrupt the last one.
	var journal []byte
	for v := uint64(1); v <= 4; v++ {
		journal = appendFixedFrame(journal, frameAdvance, v)
	}
	corrupt := make([]byte, len(journal))
	copy(corrupt, journal)
	corrupt[len(corrupt)-5] ^= 0xFF // break last frame CRC
	if err := os.WriteFile(jPath, corrupt, 0o644); err != nil {
		t.Fatal(err)
	}

	m, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer m.Close()
	if m.CurrentVersion() != 3 {
		t.Fatalf("version after corrupt frame = %d, want 3", m.CurrentVersion())
	}
	info, _ := os.Stat(jPath)
	if info.Size() >= int64(len(journal)) {
		t.Fatalf("journal not truncated: %d >= %d", info.Size(), len(journal))
	}
}

func TestReclaimWatermarkConservation(t *testing.T) {
	m := newTestManager(t)
	for i := 0; i < 10; i++ {
		_, _ = m.Bump()
	}

	old, err := m.RegisterAt(4) // pins version 4
	if err != nil {
		t.Fatal(err)
	}
	new, err := m.Register() // pins version 10
	if err != nil {
		t.Fatal(err)
	}

	var gotWatermark uint64
	r := ReclaimFunc(func(watermark uint64) error {
		gotWatermark = watermark
		return nil
	})
	wm, err := m.Reclaim(r)
	if err != nil {
		t.Fatal(err)
	}
	if wm != 4 || gotWatermark != 4 {
		t.Fatalf("watermark = %d/%d, want 4", wm, gotWatermark)
	}
	if m.SafeWatermark() != 4 {
		t.Fatalf("safe watermark = %d", m.SafeWatermark())
	}

	if err := old.Release(); err != nil {
		t.Fatal(err)
	}
	wm, err = m.Reclaim(ReclaimFunc(func(uint64) error { return nil }))
	if err != nil {
		t.Fatal(err)
	}
	if wm != 10 {
		t.Fatalf("watermark = %d, want 10", wm)
	}

	if err := new.Release(); err != nil {
		t.Fatal(err)
	}
	wm, err = m.Reclaim(ReclaimFunc(func(uint64) error { return nil }))
	if err != nil {
		t.Fatal(err)
	}
	if wm != 10 {
		t.Fatalf("watermark without views = %d, want global 10", wm)
	}
}

func TestReclaimNoViewsUsesGlobalVersion(t *testing.T) {
	m := newTestManager(t)
	for i := 0; i < 7; i++ {
		_, _ = m.Bump()
	}
	wm, err := m.Reclaim(ReclaimFunc(func(uint64) error { return nil }))
	if err != nil {
		t.Fatal(err)
	}
	if wm != 7 {
		t.Fatalf("watermark = %d, want 7", wm)
	}

	dir := m.dir
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}
	m2, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatal(err)
	}
	defer m2.Close()
	if m2.SafeWatermark() != 7 {
		t.Fatalf("durable watermark = %d, want 7", m2.SafeWatermark())
	}
}

func TestReclaimFailureIsRetriable(t *testing.T) {
	m := newTestManager(t)
	_, _ = m.Bump()
	boom := fmt.Errorf("disk busy")
	_, err := m.Reclaim(ReclaimFunc(func(uint64) error { return boom }))
	if !errors.Is(err, boom) {
		t.Fatalf("err = %v", err)
	}
	if m.SafeWatermark() != 1 {
		t.Fatalf("watermark should still be durable: %d", m.SafeWatermark())
	}
	called := false
	if _, err := m.Reclaim(ReclaimFunc(func(uint64) error {
		called = true
		return nil
	})); err != nil {
		t.Fatal(err)
	}
	if !called {
		t.Fatal("retry did not invoke reclaimer")
	}
}

func TestConcurrentRegisterReleaseNoRace(t *testing.T) {
	m := newTestManager(t)

	const goroutines = 8
	const perG = 2000
	var wg sync.WaitGroup

	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < perG; i++ {
				if _, err := m.Bump(); err != nil {
					t.Error(err)
					return
				}
				v, err := m.Register()
				if err != nil {
					t.Error(err)
					return
				}
				if i%3 == 0 {
					if err := v.Release(); err != nil {
						t.Error(err)
						return
					}
				}
			}
		}()
	}
	wg.Wait()

	if err := m.Sync(); err != nil {
		t.Fatal(err)
	}
	if m.CurrentVersion() != uint64(goroutines*perG) {
		t.Fatalf("version = %d, want %d",
			m.CurrentVersion(), goroutines*perG)
	}

	wm := m.SafeWatermark()
	for _, info := range m.ActiveViews() {
		if info.Version > m.CurrentVersion() {
			t.Fatalf("view %d above global", info.ID)
		}
		if info.Version < wm {
			t.Fatalf("view %d version %d below watermark %d",
				info.ID, info.Version, wm)
		}
	}

	dir := m.dir
	before := map[uint64]uint64{}
	for _, info := range m.ActiveViews() {
		before[info.ID] = info.Version
	}
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}
	m2, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatal(err)
	}
	defer m2.Close()
	after := m2.ActiveViews()
	if len(after) != len(before) {
		t.Fatalf("view count changed: %d -> %d", len(before), len(after))
	}
	for _, info := range after {
		if before[info.ID] != info.Version {
			t.Fatalf("view %d changed version %d -> %d",
				info.ID, before[info.ID], info.Version)
		}
	}
}

func TestCheckpointCompactionAndReplay(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "store")
	m, err := Open(Options{Directory: dir, MaxJournalBytes: 256})
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 50; i++ {
		_, _ = m.Bump()
	}
	v, err := m.Register()
	if err != nil {
		t.Fatal(err)
	}
	// The background flusher compacts once the journal exceeds MaxJournalBytes.
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) && m.Stats().Checkpoints == 0 {
		time.Sleep(5 * time.Millisecond)
	}
	if m.Stats().Checkpoints == 0 {
		t.Fatal("expected at least one size-driven checkpoint")
	}
	if err := m.Sync(); err != nil {
		t.Fatal(err)
	}
	wantVersion := m.CurrentVersion()
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}

	m2, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatal(err)
	}
	defer m2.Close()
	if m2.CurrentVersion() != wantVersion {
		t.Fatalf("version = %d, want %d", m2.CurrentVersion(), wantVersion)
	}
	active := m2.ActiveViews()
	if len(active) != 1 || active[0].ID != v.ID() {
		t.Fatalf("views after checkpoint replay = %+v", active)
	}
}

// TestCheckpointRacingMutationsConservation hammers registration/release while
// repeated checkpoints compact the journal, then reopens and asserts that the
// recovered view set exactly matches the in-memory set. This is a regression
// test for a window where a release frame could be excluded from a snapshot but
// its journal truncated, resurrecting a released view above the watermark.
func TestCheckpointRacingMutationsConservation(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "store")
	m, err := Open(Options{Directory: dir, MaxJournalBytes: 1024})
	if err != nil {
		t.Fatal(err)
	}

	var wg sync.WaitGroup
	var live []View
	var liveMu sync.Mutex

	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 0; i < 500; i++ {
			v, err := m.Register()
			if err != nil {
				t.Error(err)
				return
			}
			liveMu.Lock()
			live = append(live, v)
			liveMu.Unlock()
		}
	}()

	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 0; i < 500; i++ {
			if _, err := m.Bump(); err != nil {
				t.Error(err)
				return
			}
			liveMu.Lock()
			if len(live) > 0 && i%2 == 0 {
				v := live[len(live)-1]
				live = live[:len(live)-1]
				liveMu.Unlock()
				if err := v.Release(); err != nil {
					t.Error(err)
					return
				}
			} else {
				liveMu.Unlock()
			}
		}
	}()

	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 0; i < 100; i++ {
			if _, err := m.Reclaim(ReclaimFunc(func(uint64) error { return nil })); err != nil {
				t.Error(err)
				return
			}
		}
	}()

	wg.Wait()
	if err := m.Sync(); err != nil {
		t.Fatal(err)
	}

	before := map[uint64]uint64{}
	liveMu.Lock()
	for _, v := range live {
		before[v.ID()] = v.Version()
	}
	liveMu.Unlock()
	// Include any still-active views not tracked in live.
	for _, info := range m.ActiveViews() {
		before[info.ID] = info.Version
	}

	if err := m.Close(); err != nil {
		t.Fatal(err)
	}

	m2, err := Open(Options{Directory: dir})
	if err != nil {
		t.Fatal(err)
	}
	defer m2.Close()

	after := m2.ActiveViews()
	if len(after) != len(before) {
		t.Fatalf("view conservation broken: %d before, %d after reopen",
			len(before), len(after))
	}
	for _, info := range after {
		if before[info.ID] != info.Version {
			t.Fatalf("view %d version mismatch: %d vs %d",
				info.ID, before[info.ID], info.Version)
		}
		if info.Version < m2.SafeWatermark() {
			t.Fatalf("resurrected/reclaimable view %d at %d below watermark %d",
				info.ID, info.Version, m2.SafeWatermark())
		}
	}
}
