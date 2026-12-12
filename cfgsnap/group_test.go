package cfgsnap

import (
	"context"
	"fmt"
	"sync"
	"testing"
	"time"
)

func TestGroupCommit(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, WithGroupCommit(2*time.Millisecond))
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	const writers = 8
	const rounds = 150
	var wg sync.WaitGroup
	revisions := make([][]uint64, writers)
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < rounds; i++ {
				rev, err := s.Commit(context.Background(), []Entry{{
					Namespace: fmt.Sprintf("ns-%d", id%3),
					Key:       fmt.Sprintf("k-%d", i),
					Value:     []byte(fmt.Sprintf("%d:%d", id, i)),
				}})
				if err != nil {
					t.Errorf("commit: %v", err)
					return
				}
				revisions[id] = append(revisions[id], rev)
			}
		}(w)
	}
	wg.Wait()

	want := uint64(writers * rounds)
	head, err := s.CurrentRevision()
	if err != nil {
		t.Fatalf("head: %v", err)
	}
	if head != want {
		t.Fatalf("head = %d, want %d", head, want)
	}

	// Every issued revision must be unique with no gaps.
	seen := make(map[uint64]bool, want)
	for _, revs := range revisions {
		for _, rev := range revs {
			if seen[rev] {
				t.Fatalf("revision %d handed out twice", rev)
			}
			seen[rev] = true
		}
	}
	for rev := uint64(1); rev <= want; rev++ {
		if !seen[rev] {
			t.Fatalf("revision %d missing from responses", rev)
		}
	}

	// Close must drain and persist every queued commit.
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s2.Close()
	if head, _ := s2.CurrentRevision(); head != want {
		t.Fatalf("head after restart = %d, want %d", head, want)
	}

	// Sample historical revisions remain fully traceable.
	for rev := uint64(1); rev <= want; rev += 29 {
		if _, err := s2.SnapshotAt(fmt.Sprintf("ns-%d", rev%3), rev); err != nil {
			t.Fatalf("snapshot@%d: %v", rev, err)
		}
	}
}

func TestGroupCommitClosed(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, WithGroupCommit(time.Millisecond))
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if _, err := s.Commit(context.Background(), []Entry{{
		Namespace: "ns", Key: "k", Value: []byte("v"),
	}}); err != ErrClosed {
		t.Fatalf("commit after close err = %v, want ErrClosed", err)
	}
	if err := s.Close(); err != ErrClosed {
		t.Fatalf("double close err = %v, want ErrClosed", err)
	}
}
