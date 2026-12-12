package delaystore

import (
	"fmt"
	"math/rand"
	"testing"
	"time"
)

const scaleTasks = 500_000

func fillStore(b testing.TB, dir string, n int, due time.Time) *Store {
	s, err := Open(dir, nil)
	if err != nil {
		b.Fatalf("Open: %v", err)
	}
	for i := 0; i < n; i++ {
		if err := s.Add(Task{ID: fmt.Sprintf("task-%d", i), Due: due}); err != nil {
			b.Fatalf("Add: %v", err)
		}
	}
	return s
}

// BenchmarkAdvanceScan500K measures a single due-scan advance over 500k
// active tasks while a goroutine cancels tasks concurrently. Requirement:
// <= 500us per advance.
func BenchmarkAdvanceScan500K(b *testing.B) {
	s := fillStore(b, b.TempDir(), scaleTasks, time.Now().Add(time.Hour))
	defer s.Close()

	stop := make(chan struct{})
	go func() {
		r := rand.New(rand.NewSource(1))
		for {
			select {
			case <-stop:
				return
			default:
				s.Cancel(fmt.Sprintf("task-%d", r.Intn(scaleTasks)))
			}
		}
	}()
	defer close(stop)

	now := time.Now()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.Advance(now, nil); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkAdvanceDeliverBatch measures an advance that expires a batch of
// 1000 tasks out of 500k (WAL deliver records + heap pops + callbacks).
func BenchmarkAdvanceDeliverBatch(b *testing.B) {
	s := fillStore(b, b.TempDir(), scaleTasks, time.Now().Add(time.Hour))
	defer s.Close()

	now := time.Now()
	sink := func(Task) {}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		b.StopTimer()
		for j := 0; j < 1000; j++ {
			id := fmt.Sprintf("due-%d-%d", i, j)
			if err := s.Add(Task{ID: id, Due: now}); err != nil {
				b.Fatal(err)
			}
		}
		b.StartTimer()
		if _, err := s.Advance(now, sink); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkRecover500K measures process-restart recovery with 500k pending
// tasks persisted in the WAL. Requirement: < 2s.
func BenchmarkRecover500K(b *testing.B) {
	dir := b.TempDir()
	s := fillStore(b, dir, scaleTasks, time.Now().Add(time.Hour))
	if err := s.Close(); err != nil {
		b.Fatal(err)
	}

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		s, err := Open(dir, nil)
		if err != nil {
			b.Fatal(err)
		}
		if st := s.Stats(); st.Active != scaleTasks {
			b.Fatalf("recovered %d tasks, want %d", st.Active, scaleTasks)
		}
		if err := s.Close(); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkAdd measures sustained enqueue throughput.
func BenchmarkAdd(b *testing.B) {
	s, err := Open(b.TempDir(), nil)
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	due := time.Now().Add(time.Hour)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := s.Add(Task{ID: fmt.Sprintf("a-%d", i), Due: due}); err != nil {
			b.Fatal(err)
		}
	}
}
