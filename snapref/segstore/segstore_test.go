package segstore

import (
	"errors"
	"path/filepath"
	"testing"
)

func TestPutGetReclaim(t *testing.T) {
	s, err := Open(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	for v := uint64(1); v <= 5; v++ {
		if err := s.Put(v, []byte{byte(v)}); err != nil {
			t.Fatal(err)
		}
	}
	got, err := s.Get(3)
	if err != nil || len(got) != 1 || got[0] != 3 {
		t.Fatalf("get = %v, %v", got, err)
	}
	if _, err := s.Get(99); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expected ErrNotFound, got %v", err)
	}

	if err := s.ReclaimBelow(4); err != nil {
		t.Fatal(err)
	}
	versions, err := s.Versions()
	if err != nil {
		t.Fatal(err)
	}
	want := []uint64{4, 5}
	if len(versions) != len(want) {
		t.Fatalf("versions = %v, want %v", versions, want)
	}
	for i, v := range want {
		if versions[i] != v {
			t.Fatalf("versions = %v, want %v", versions, want)
		}
	}

	// Reclaim is idempotent and tolerates repeated invocation.
	if err := s.ReclaimBelow(4); err != nil {
		t.Fatal(err)
	}
	if ok, _ := s.Has(1); ok {
		t.Fatal("segment 1 should have been reclaimed")
	}
	if ok, _ := s.Has(4); !ok {
		t.Fatal("segment 4 must survive (watermark boundary)")
	}
}

func TestReopenPreservesSegments(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if err := s.Put(7, []byte("seven")); err != nil {
		t.Fatal(err)
	}
	s2, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	data, err := s2.Get(7)
	if err != nil || string(data) != "seven" {
		t.Fatalf("reopen get = %q, %v", data, err)
	}
	if versions, err := s2.Versions(); err != nil || len(versions) != 1 ||
		versions[0] != 7 {
		t.Fatalf("versions after reopen = %v, %v", versions, err)
	}
}

func TestSegmentNameRoundTrip(t *testing.T) {
	for _, v := range []uint64{0, 1, 42, 1 << 40} {
		name := segmentName(v)
		got, ok := parseSegmentName(name)
		if !ok || got != v {
			t.Fatalf("round trip %d -> %s -> %d (%v)", v, name, got, ok)
		}
	}
	if _, ok := parseSegmentName(filepath.Base(t.TempDir()) + ".tmp"); ok {
		t.Fatal("non-segment file must not parse")
	}
}
