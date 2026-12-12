package cfgsnap

import (
	"context"
	"errors"
	"testing"
)

func testStore(t *testing.T, opts ...Option) (*Store, string) {
	t.Helper()
	dir := t.TempDir()
	s, err := Open(dir, opts...)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	t.Cleanup(func() { _ = s.Close() })
	return s, dir
}

func mustCommit(t *testing.T, s *Store, batch []Entry) uint64 {
	t.Helper()
	rev, err := s.Commit(context.Background(), batch)
	if err != nil {
		t.Fatalf("commit: %v", err)
	}
	return rev
}

func mustValue(t *testing.T, s *Store, ns, key string, rev uint64) string {
	t.Helper()
	v, ok, err := s.Get(ns, key, rev)
	if err != nil {
		t.Fatalf("get %s/%s@%d: %v", ns, key, rev, err)
	}
	if !ok {
		t.Fatalf("get %s/%s@%d: key missing", ns, key, rev)
	}
	return string(v)
}

func TestCommitAndSnapshot(t *testing.T) {
	s, _ := testStore(t)
	ctx := context.Background()

	r1 := mustCommit(t, s, []Entry{
		{Namespace: "ns-a", Key: "k1", Value: []byte("v1")},
		{Namespace: "ns-a", Key: "k2", Value: []byte("v2")},
		{Namespace: "ns-b", Key: "k1", Value: []byte("b-v1")},
	})
	if r1 != 1 {
		t.Fatalf("first revision = %d, want 1", r1)
	}

	r2 := mustCommit(t, s, []Entry{
		{Namespace: "ns-a", Key: "k1", Value: []byte("v1-new")},
		{Namespace: "ns-a", Key: "k3", Value: []byte("v3")},
	})
	if r2 != 2 {
		t.Fatalf("second revision = %d, want 2", r2)
	}

	// Historical snapshots are immutable.
	if got := mustValue(t, s, "ns-a", "k1", r1); got != "v1" {
		t.Fatalf("k1@r1 = %q, want v1", got)
	}
	if got := mustValue(t, s, "ns-a", "k1", 0); got != "v1-new" {
		t.Fatalf("k1@head = %q, want v1-new", got)
	}
	if _, ok, err := s.Get("ns-a", "k3", r1); err != nil || ok {
		t.Fatalf("k3@r1 should not exist, ok=%v err=%v", ok, err)
	}

	snap, err := s.SnapshotAt("ns-a", r1)
	if err != nil {
		t.Fatalf("snapshot: %v", err)
	}
	want := map[string]string{"k1": "v1", "k2": "v2"}
	if len(snap) != len(want) {
		t.Fatalf("snapshot size = %d, want %d", len(snap), len(want))
	}
	for _, kv := range snap {
		if want[kv.Key] != string(kv.Value) {
			t.Fatalf("snapshot %s = %q, want %q", kv.Key, kv.Value, want[kv.Key])
		}
	}

	// Returned values are independent copies.
	v, _, _ := s.Get("ns-a", "k1", 0)
	v[0] = 'X'
	if got := mustValue(t, s, "ns-a", "k1", 0); got != "v1-new" {
		t.Fatalf("store value mutated through returned slice: %q", got)
	}

	if _, err := s.Commit(ctx, nil); !errors.Is(err, ErrEmptyBatch) {
		t.Fatalf("empty batch err = %v, want ErrEmptyBatch", err)
	}
	if _, err := s.Commit(ctx, []Entry{{Namespace: "", Key: "k"}}); !errors.Is(err, ErrInvalidEntry) {
		t.Fatalf("invalid entry err = %v, want ErrInvalidEntry", err)
	}
	if _, _, err := s.Get("ns-a", "k1", 9999); !errors.Is(err, ErrInvalidRevision) {
		t.Fatalf("future revision err = %v, want ErrInvalidRevision", err)
	}
}

func TestDeleteAndEmptyValue(t *testing.T) {
	s, _ := testStore(t)
	r1 := mustCommit(t, s, []Entry{
		{Namespace: "ns", Key: "k", Value: []byte("")},
		{Namespace: "ns", Key: "gone", Value: []byte("x")},
	})
	if got := mustValue(t, s, "ns", "k", r1); got != "" {
		t.Fatalf("empty value round trip failed: %q", got)
	}
	r2 := mustCommit(t, s, []Entry{{Namespace: "ns", Key: "gone", Delete: true}})
	if _, ok, err := s.Get("ns", "gone", r2); err != nil || ok {
		t.Fatalf("deleted key visible at r2: ok=%v err=%v", ok, err)
	}
	if got := mustValue(t, s, "ns", "gone", r1); got != "x" {
		t.Fatalf("deleted key history lost: %q", got)
	}
}

func TestStatsAndNamespaces(t *testing.T) {
	s, _ := testStore(t)
	mustCommit(t, s, []Entry{
		{Namespace: "alpha", Key: "a1", Value: []byte("1")},
		{Namespace: "alpha", Key: "a2", Value: []byte("2")},
		{Namespace: "beta", Key: "b1", Value: []byte("3")},
	})

	names, err := s.Namespaces()
	if err != nil {
		t.Fatalf("namespaces: %v", err)
	}
	if len(names) != 2 || names[0] != "alpha" || names[1] != "beta" {
		t.Fatalf("namespaces = %v, want [alpha beta]", names)
	}
	st, err := s.Stats()
	if err != nil {
		t.Fatalf("stats: %v", err)
	}
	if st.Revision != 1 || st.Namespaces != 2 || st.Keys != 3 {
		t.Fatalf("stats = %+v, want rev=1 ns=2 keys=3", st)
	}

	// Deleting every key of a namespace removes it from the live listing.
	mustCommit(t, s, []Entry{
		{Namespace: "beta", Key: "b1", Delete: true},
	})
	names, _ = s.Namespaces()
	if len(names) != 1 || names[0] != "alpha" {
		t.Fatalf("namespaces after delete = %v, want [alpha]", names)
	}
}

func TestCloseRejectsFurtherUse(t *testing.T) {
	s, _ := testStore(t)
	mustCommit(t, s, []Entry{{Namespace: "ns", Key: "k", Value: []byte("v")}})
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if _, err := s.CurrentRevision(); err != ErrClosed {
		t.Fatalf("current after close err = %v, want ErrClosed", err)
	}
	if _, _, err := s.Get("ns", "k", 0); err != ErrClosed {
		t.Fatalf("get after close err = %v, want ErrClosed", err)
	}
	if _, err := s.SnapshotAt("ns", 0); err != ErrClosed {
		t.Fatalf("snapshot after close err = %v, want ErrClosed", err)
	}
}
