package backupguard

import (
	"context"
	"sync"
	"testing"
	"time"
)

func BenchmarkSegmentPublishBaseline(b *testing.B) {
	log := NewSegmentLog()
	payload := make([]byte, 64)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := log.Publish(payload); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkCoordinatedPipeline measures Publish while a backup session verifies
// and checkpoints segments and a truncator deletes the confirmed fence. The
// coordination primitives are not invoked by Publish itself.
func BenchmarkCoordinatedPipeline(b *testing.B) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	log := NewSegmentLog()
	registry := NewRegistry()
	store := NewMemoryCheckpointStore()
	manager := NewManager(log, registry, store)
	session, err := manager.OpenSession(ctx, "benchmark")
	if err != nil {
		b.Fatal(err)
	}
	defer session.Close()

	remote := NewMemorySink()
	backupDone := make(chan struct{})
	go func() {
		defer close(backupDone)
		for {
			_, runErr := session.Run(ctx, remote, RunOptions{Follow: true, MaxSegments: 256})
			if runErr != nil {
				return
			}
		}
	}()

	truncator := NewTruncator(registry, log)
	cleanerStop := make(chan struct{})
	var cleanerWG sync.WaitGroup
	cleanerWG.Add(1)
	go func() {
		defer cleanerWG.Done()
		ticker := time.NewTicker(time.Millisecond)
		defer ticker.Stop()
		for {
			select {
			case <-cleanerStop:
				return
			case <-ctx.Done():
				return
			case <-ticker.C:
				_, _, _ = truncator.TryTruncate()
			}
		}
	}()

	payload := make([]byte, 64)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := log.Publish(payload); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()

	cancel()
	<-backupDone
	close(cleanerStop)
	cleanerWG.Wait()
	b.Logf("remote_segments=%d retained_segments=%d", remote.Len(), log.Len())
}
