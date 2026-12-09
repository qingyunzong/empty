package expiryguard

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"sync"
	"testing"
	"time"
)

type fakeClock struct {
	mu  sync.Mutex
	now time.Time
}

func (c *fakeClock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.now
}

func (c *fakeClock) Advance(d time.Duration) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.now = c.now.Add(d)
}

func newTestEngine(t *testing.T, opts Options) *Engine {
	t.Helper()
	if opts.Dir == "" {
		opts.Dir = t.TempDir()
	}
	engine, err := Open(opts)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = engine.Close() })
	return engine
}

func assertRawValuesAbsent(t *testing.T, engine *Engine, marker string) {
	t.Helper()
	stored, err := engine.store.ScanAll()
	if err != nil {
		t.Fatalf("ScanAll: %v", err)
	}
	for _, version := range stored {
		if bytes.Contains(version.Record.Value, []byte(marker)) {
			t.Fatalf("marker %q still physically present in layer %s record version %d", marker, version.Layer, version.Record.Version)
		}
	}
}

func TestPutGetClonesValuesAndMissing(t *testing.T) {
	engine := newTestEngine(t, Options{})
	value := []byte("hello")
	version, err := engine.Put("key", value, time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	if version != 1 {
		t.Fatalf("version=%d", version)
	}
	value[0] = 'X'
	got, err := engine.Get("key")
	if err != nil {
		t.Fatal(err)
	}
	if string(got) != "hello" {
		t.Fatalf("value mutated through caller: %q", got)
	}

	if _, err := engine.Get("missing"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("missing error=%v", err)
	}

	entry, err := engine.GetEntry("key")
	if err != nil {
		t.Fatal(err)
	}
	if entry.Version != 1 || entry.ExpiresAt.IsZero() {
		t.Fatalf("bad entry metadata: %+v", entry)
	}
}

func TestTTLBoundaryUsesAbsoluteExpiry(t *testing.T) {
	clock := &fakeClock{now: time.Unix(1_800_000_000, 0)}
	engine := newTestEngine(t, Options{Now: clock.Now})

	if _, err := engine.Put("key", []byte("live"), time.Second); err != nil {
		t.Fatal(err)
	}
	clock.Advance(time.Second)
	if _, err := engine.Get("key"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("at expiry boundary expected ErrNotFound, got %v", err)
	}
}

func TestCleanupExactExpiredVersionsAndRestart(t *testing.T) {
	dir := t.TempDir()
	clock := &fakeClock{now: time.Unix(1_800_000_000, 0)}
	open := func() *Engine {
		return newTestEngine(t, Options{Dir: dir, Now: clock.Now, MaxSegmentRecords: 3})
	}
	engine := open()

	const keys = 24
	for i := 0; i < keys; i++ {
		key := fmt.Sprintf("key-%02d", i)
		oldValue := []byte(fmt.Sprintf("OLD-VALUE-%02d", i))
		if _, err := engine.PutWithExpiry(key, oldValue, clock.Now().Add(-time.Minute)); err != nil {
			t.Fatal(err)
		}
		liveValue := []byte(fmt.Sprintf("LIVE-VALUE-%02d", i))
		if _, err := engine.Put(key, liveValue, time.Hour); err != nil {
			t.Fatal(err)
		}
	}

	report, err := engine.Cleanup(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if report.Batches != 1 || report.ItemsRemoved != keys || report.KeysTouched != keys {
		t.Fatalf("unexpected report: %+v", report)
	}

	for i := 0; i < keys; i++ {
		key := fmt.Sprintf("key-%02d", i)
		want := fmt.Sprintf("LIVE-VALUE-%02d", i)
		got, err := engine.Get(key)
		if err != nil {
			t.Fatalf("after cleanup Get %s: %v", key, err)
		}
		if string(got) != want {
			t.Fatalf("key %s got %q want %q", key, got, want)
		}
	}
	assertRawValuesAbsent(t, engine, "OLD-VALUE-")

	logRecords, err := engine.CleanupLog().ReadAll()
	if err != nil {
		t.Fatal(err)
	}
	if len(logRecords) != 2 || logRecords[0].Kind != 1 || logRecords[1].Kind != 2 {
		t.Fatalf("cleanup log did not contain batch+completion: %+v", logRecords)
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}

	reopened := open()
	for i := 0; i < keys; i++ {
		key := fmt.Sprintf("key-%02d", i)
		want := fmt.Sprintf("LIVE-VALUE-%02d", i)
		got, err := reopened.Get(key)
		if err != nil {
			t.Fatalf("reopened Get %s: %v", key, err)
		}
		if string(got) != want {
			t.Fatalf("restart resurrected/changed %s: %q", key, got)
		}
	}
	assertRawValuesAbsent(t, reopened, "OLD-VALUE-")

	secondReport, err := reopened.Cleanup(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if secondReport.ItemsRemoved != 0 || secondReport.Batches != 0 {
		t.Fatalf("idempotent cleanup report wrong: %+v", secondReport)
	}

	newVersion, err := reopened.Put("key-00", []byte("AFTER-RESTART"), time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if newVersion <= keys {
		t.Fatalf("version counter reused after cleanup: new=%d", newVersion)
	}
	if got, err := reopened.Get("key-00"); err != nil || string(got) != "AFTER-RESTART" {
		t.Fatalf("post-restart write not visible: %q %v", got, err)
	}
}

func TestDeleteUsesCausalPhysicalReclaim(t *testing.T) {
	engine := newTestEngine(t, Options{MaxSegmentRecords: 2})
	if _, err := engine.Put("del", []byte("v1"), 0); err != nil {
		t.Fatal(err)
	}
	if _, err := engine.Put("del", []byte("v2"), 0); err != nil {
		t.Fatal(err)
	}
	removed, err := engine.Delete(context.Background(), "del")
	if err != nil || removed != 2 {
		t.Fatalf("Delete removed=%d err=%v", removed, err)
	}
	if _, err := engine.Get("del"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("deleted key visible: %v", err)
	}
	assertRawValuesAbsent(t, engine, "v1")
	assertRawValuesAbsent(t, engine, "v2")

	dir := engine.dir
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
	reopened, err := Open(Options{Dir: dir, MaxSegmentRecords: 2})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = reopened.Close() })
	if _, err := reopened.Get("del"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("deleted key resurrected after restart: %v", err)
	}
}

func TestSecondOpenRejectsLockedDirectory(t *testing.T) {
	dir := t.TempDir()
	first, err := Open(Options{Dir: dir})
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()

	_, err = Open(Options{Dir: dir})
	if !errors.Is(err, ErrLocked) {
		t.Fatalf("expected ErrLocked, got %v", err)
	}
}
