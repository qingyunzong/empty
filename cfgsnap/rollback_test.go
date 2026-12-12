package cfgsnap

import (
	"context"
	"errors"
	"testing"
)

func TestRollback(t *testing.T) {
	s, dir := testStore(t)

	r1 := mustCommit(t, s, []Entry{
		{Namespace: "app", Key: "host", Value: []byte("h1")},
		{Namespace: "app", Key: "mode", Value: []byte("debug")},
		{Namespace: "db", Key: "dsn", Value: []byte("dsn-1")},
	})
	mustCommit(t, s, []Entry{
		{Namespace: "app", Key: "host", Value: []byte("h2")},
		{Namespace: "app", Key: "mode", Delete: true},
		{Namespace: "db", Key: "dsn", Value: []byte("dsn-2")},
		{Namespace: "db", Key: "pool", Value: []byte("10")},
	})
	r3 := mustCommit(t, s, []Entry{
		{Namespace: "app", Key: "host", Value: []byte("h3")},
	})

	rb, err := s.Rollback(context.Background(), r1)
	if err != nil {
		t.Fatalf("rollback: %v", err)
	}
	if rb <= r3 {
		t.Fatalf("rollback revision %d must exceed head %d", rb, r3)
	}

	app, _ := s.SnapshotAt("app", rb)
	got := map[string]string{}
	for _, kv := range app {
		got[kv.Key] = string(kv.Value)
	}
	if len(got) != 2 || got["host"] != "h1" || got["mode"] != "debug" {
		t.Fatalf("app after rollback = %v, want host=h1 mode=debug", got)
	}
	db, _ := s.SnapshotAt("db", rb)
	if len(db) != 1 || db[0].Key != "dsn" || string(db[0].Value) != "dsn-1" {
		t.Fatalf("db after rollback = %v, want only dsn=dsn-1", db)
	}

	// The target snapshot itself stays readable and untouched.
	if got := mustValue(t, s, "app", "host", r1); got != "h1" {
		t.Fatalf("target revision mutated: %q", got)
	}

	// Rollback result must survive a restart.
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s2.Close()
	if rev, _ := s2.CurrentRevision(); rev != rb {
		t.Fatalf("head after restart = %d, want %d", rev, rb)
	}
	app2, _ := s2.SnapshotAt("app", 0)
	if len(app2) != 2 {
		t.Fatalf("app state lost across restart: %v", app2)
	}

	if _, err := s2.Rollback(context.Background(), 0); !errors.Is(err, ErrInvalidRevision) {
		t.Fatalf("rollback to 0 err = %v, want ErrInvalidRevision", err)
	}
	head, _ := s2.CurrentRevision()
	if _, err := s2.Rollback(context.Background(), head+1); !errors.Is(err, ErrInvalidRevision) {
		t.Fatalf("rollback to future err = %v, want ErrInvalidRevision", err)
	}
}

func TestRollbackToEmptyAndBack(t *testing.T) {
	s, _ := testStore(t)
	mustCommit(t, s, []Entry{{Namespace: "ns", Key: "k", Value: []byte("v")}})
	r2 := mustCommit(t, s, []Entry{{Namespace: "ns", Key: "k", Value: []byte("v2")}})

	// Restore the state at revision 1 by targeting an earlier point whose
	// state differs; then roll forward again to prove chains stay intact.
	rb, err := s.Rollback(context.Background(), 1)
	if err != nil {
		t.Fatalf("rollback: %v", err)
	}
	if got := mustValue(t, s, "ns", "k", rb); got != "v" {
		t.Fatalf("k after rollback = %q, want v", got)
	}
	rb2, err := s.Rollback(context.Background(), r2)
	if err != nil {
		t.Fatalf("rollback forward: %v", err)
	}
	if got := mustValue(t, s, "ns", "k", rb2); got != "v2" {
		t.Fatalf("k after forward rollback = %q, want v2", got)
	}
	// Every intermediate revision remains traceable.
	for _, rev := range []uint64{1, r2, rb, rb2} {
		snap, err := s.SnapshotAt("ns", rev)
		if err != nil {
			t.Fatalf("snapshot rev %d: %v", rev, err)
		}
		if len(snap) != 1 {
			t.Fatalf("rev %d snapshot = %v, want one key", rev, snap)
		}
	}
}

func TestRollbackEdgeCases(t *testing.T) {
	s, _ := testStore(t)

	// An empty store has no revision 1 to target.
	if _, err := s.Rollback(context.Background(), 1); !errors.Is(err, ErrInvalidRevision) {
		t.Fatalf("rollback on empty store err = %v, want ErrInvalidRevision", err)
	}

	head := mustCommit(t, s, []Entry{{Namespace: "ns", Key: "k", Value: []byte("v")}})

	// Rolling back to the current head is a no-op that returns the same rev.
	got, err := s.Rollback(context.Background(), head)
	if err != nil {
		t.Fatalf("rollback to head: %v", err)
	}
	if got != head {
		t.Fatalf("no-op rollback returned %d, want %d", got, head)
	}
	if newHead, _ := s.CurrentRevision(); newHead != head {
		t.Fatalf("no-op rollback advanced head to %d", newHead)
	}

	// A cancelled context before the commit starts must fail without writing.
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	if _, err := s.Commit(ctx, []Entry{{Namespace: "ns", Key: "k2", Value: []byte("v2")}}); !errors.Is(err, context.Canceled) {
		t.Fatalf("cancelled commit err = %v, want context.Canceled", err)
	}
	if cur, _ := s.CurrentRevision(); cur != head {
		t.Fatalf("cancelled commit changed revision to %d", cur)
	}
}
