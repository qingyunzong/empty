package backupguard

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"runtime"
	"strconv"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

type faultSink struct {
	inner           *MemorySink
	calls           atomic.Int64
	failEvery       int64
	storeBeforeFail bool
	disconnects     atomic.Int64
}

func (s *faultSink) WriteSegment(ctx context.Context, segment Segment) error {
	call := s.calls.Add(1)
	if s.failEvery > 0 && call%s.failEvery == 0 {
		s.disconnects.Add(1)
		if s.storeBeforeFail {
			_ = s.inner.WriteSegment(ctx, segment)
		}
		return fmt.Errorf("%w: seq=%d call=%d", ErrSinkDisconnected, segment.Seq, call)
	}
	return s.inner.WriteSegment(ctx, segment)
}

// TestConcurrentWriteDeleteAndResume is the main acceptance stress test. Four
// writers publish a contiguous sequence stream while a cleaner truncates only
// the registered cursor's confirmed fence and a faulting backup repeatedly
// reconnects from its hash checkpoint. The final remote replica must contain
// every segment with a valid hash chain.
func TestConcurrentWriteDeleteAndResume(t *testing.T) {
	perWriter := 40
	if testing.Short() {
		perWriter = 8
	}
	if raw := os.Getenv("BACKUPGUARD_STRESS_PER_WRITER"); raw != "" {
		value, err := strconv.Atoi(raw)
		if err != nil || value <= 0 {
			t.Fatalf("invalid BACKUPGUARD_STRESS_PER_WRITER=%q: %v", raw, err)
		}
		perWriter = value
	}
	const writers = 4
	total := uint64(writers * perWriter)

	timeout := 30 * time.Second
	if perWriter > 100 {
		timeout = 2 * time.Minute
	}
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()

	log := NewSegmentLog()
	registry := NewRegistry()
	checkpoints := NewMemoryCheckpointStore()
	remote := NewMemorySink()
	sink := &faultSink{inner: remote, failEvery: 11, storeBeforeFail: true}
	manager := NewManager(log, registry, checkpoints)
	truncator := NewTruncator(registry, log)

	session, err := manager.OpenSession(ctx, "stress-backup")
	if err != nil {
		t.Fatalf("open stress session: %v", err)
	}
	defer session.Close()

	cleanerStop := make(chan struct{})
	cleanerErrs := make(chan error, 8)
	var deletedSegments atomic.Int64
	var cleanerWG sync.WaitGroup
	cleanerWG.Add(1)
	go func() {
		defer cleanerWG.Done()
		ticker := time.NewTicker(2 * time.Millisecond)
		defer ticker.Stop()
		for {
			select {
			case <-cleanerStop:
				return
			case <-ctx.Done():
				return
			case <-ticker.C:
				report, ran, err := truncator.TryTruncate()
				if err != nil {
					select {
					case cleanerErrs <- err:
					default:
					}
					return
				}
				if ran {
					deletedSegments.Add(int64(len(report.Deleted)))
				}
			}
		}
	}()

	backupDone := make(chan struct{})
	var backupErrMu sync.Mutex
	var backupErr error
	go func() {
		defer close(backupDone)
		for {
			select {
			case <-ctx.Done():
				return
			default:
			}

			report, runErr := session.Run(ctx, sink, RunOptions{
				MaxSegments: 13,
				StopAtSeq:   total,
				Follow:      true,
			})
			if runErr == nil && report.LastSeq >= total {
				return
			}
			if runErr != nil && errors.Is(runErr, ErrSinkDisconnected) {
				continue
			}
			if runErr != nil && errors.Is(runErr, context.Canceled) {
				return
			}
			backupErrMu.Lock()
			backupErr = runErr
			backupErrMu.Unlock()
			return
		}
	}()

	writerStart := time.Now()
	writerErrs := make(chan error, writers)
	var writerWG sync.WaitGroup
	for writer := 0; writer < writers; writer++ {
		writerWG.Add(1)
		go func(writer int) {
			defer writerWG.Done()
			for index := 0; index < perWriter; index++ {
				payload := make([]byte, 64)
				binary.BigEndian.PutUint64(payload[0:8], uint64(writer))
				binary.BigEndian.PutUint64(payload[8:16], uint64(index))
				for offset := 16; offset < len(payload); offset++ {
					payload[offset] = byte(writer*31 + index + offset)
				}
				if _, err := log.Publish(payload); err != nil {
					writerErrs <- err
					return
				}
				if (index+writer)%17 == 0 {
					runtime.Gosched()
				}
			}
		}(writer)
	}
	writerWG.Wait()
	writerDuration := time.Since(writerStart)
	close(writerErrs)
	for err := range writerErrs {
		if err != nil {
			t.Fatalf("writer failed: %v", err)
		}
	}

	deletionDeadline := time.Now().Add(5 * time.Second)
	for deletedSegments.Load() == 0 && time.Now().Before(deletionDeadline) {
		time.Sleep(time.Millisecond)
	}
	if deletedSegments.Load() == 0 {
		t.Fatal("concurrent cleaner never deleted a segment protected by the cursor fence")
	}

	select {
	case <-backupDone:
	case <-time.After(timeout + 10*time.Second):
		t.Fatal("backup stress did not finish before the test deadline")
	}
	backupErrMu.Lock()
	if backupErr != nil {
		t.Fatalf("backup stress failed: %v", backupErr)
	}
	backupErrMu.Unlock()

	close(cleanerStop)
	cleanerWG.Wait()
	select {
	case err := <-cleanerErrs:
		t.Fatalf("cleaner failed: %v", err)
	default:
	}

	if err := remote.VerifyContiguous(total); err != nil {
		t.Fatalf("remote backup has a data hole or broken hash chain: %v", err)
	}
	if checkpoint := session.Checkpoint(); checkpoint.LastSeq != total || checkpoint.NextSeq != total+1 {
		t.Fatalf("session checkpoint = %+v, want last=%d next=%d", checkpoint, total, total+1)
	}
	saved, err := checkpoints.LoadCheckpoint(ctx, "stress-backup")
	if err != nil {
		t.Fatalf("load final checkpoint: %v", err)
	}
	if saved.LastSeq != total {
		t.Fatalf("durable checkpoint last_seq=%d, want %d", saved.LastSeq, total)
	}
	if sink.disconnects.Load() == 0 {
		t.Fatal("fault sink never disconnected; resume path was not exercised")
	}
	if remote.WriteCount() < int64(total) {
		t.Fatalf("remote writes=%d, want at least %d", remote.WriteCount(), total)
	}

	finalTruncate, err := truncator.Truncate()
	if err != nil {
		t.Fatalf("final truncation: %v", err)
	}
	if finalTruncate.Through != total {
		t.Fatalf("final truncate through=%d, want %d", finalTruncate.Through, total)
	}
	if log.Len() != 0 {
		t.Fatalf("log retained %d segments after confirmed backup", log.Len())
	}
	if err := session.Close(); err != nil {
		t.Fatal(err)
	}

	t.Logf("stress OK: total_segments=%d writers=%d writer_duration=%s write_rate=%.0f seg/s concurrent_deleted=%d reconnects=%d remote_writes=%d",
		total, writers, writerDuration, float64(total)/writerDuration.Seconds(),
		deletedSegments.Load(), sink.disconnects.Load(), remote.WriteCount())
}

// TestRegistryTruncationConcurrentRegistration hammers non-blocking cursor
// registration against deletion batches. The race detector validates the
// registry barrier and map/atomic checkpoint access.
func TestRegistryTruncationConcurrentRegistration(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	const segmentCount = 120
	log := NewSegmentLog()
	initial := make([]Segment, segmentCount)
	for index := 0; index < segmentCount; index++ {
		segment, err := log.Publish([]byte(fmt.Sprintf("registration-race-%04d", index+1)))
		if err != nil {
			t.Fatal(err)
		}
		initial[index] = segment
	}

	registry := NewRegistry()
	truncator := NewTruncator(registry, log)

	var cleanerWG sync.WaitGroup
	for worker := 0; worker < 2; worker++ {
		cleanerWG.Add(1)
		go func() {
			defer cleanerWG.Done()
			for {
				select {
				case <-ctx.Done():
					return
				default:
				}
				_, _, _ = truncator.TryTruncate()
				runtime.Gosched()
			}
		}()
	}

	var registrarWG sync.WaitGroup
	for worker := 0; worker < 4; worker++ {
		registrarWG.Add(1)
		go func(worker int) {
			defer registrarWG.Done()
			for index := 0; index < 20; index++ {
				seq := uint64((worker*20 + index) % segmentCount)
				var checkpoint Checkpoint
				if seq == 0 {
					checkpoint = InitialCheckpoint()
				} else {
					checkpoint = Checkpoint{
						NextSeq:  seq + 1,
						LastSeq:  seq,
						LastHash: initial[seq-1].Hash,
					}
				}
				id := CursorID(fmt.Sprintf("race-cursor-%d-%d", worker, index))
				for {
					_, err := registry.TryRegister(id, checkpoint)
					if err == nil || errors.Is(err, ErrCursorExists) {
						break
					}
					if !errors.Is(err, ErrRegistrationBusy) {
						t.Errorf("register %s: %v", id, err)
						return
					}
					select {
					case <-ctx.Done():
						return
					case <-time.After(time.Microsecond):
					}
				}
			}
		}(worker)
	}

	registrarWG.Wait()
	cancel()
	cleanerWG.Wait()

	if got := registry.Len(); got != 80 {
		t.Fatalf("registered cursors = %d, want 80", got)
	}
	report, err := truncator.Truncate()
	if err != nil {
		t.Fatal(err)
	}
	if report.Through != 0 {
		t.Fatalf("final fence with genesis cursor = %d, want 0", report.Through)
	}
}

func TestConcurrentCursorCheckpointReads(t *testing.T) {
	cursor := newCursor("concurrent-checkpoint", InitialCheckpoint())
	var confirmWG sync.WaitGroup
	confirmWG.Add(1)
	go func() {
		defer confirmWG.Done()
		checkpoint := InitialCheckpoint()
		for seq := uint64(1); seq <= 500; seq++ {
			checkpoint = Checkpoint{
				NextSeq:  seq + 1,
				LastSeq:  seq,
				LastHash: Hash{byte(seq), byte(seq >> 8)},
			}
			if err := cursor.Confirm(checkpoint); err != nil {
				t.Errorf("confirm seq %d: %v", seq, err)
				return
			}
		}
	}()

	var readerWG sync.WaitGroup
	for reader := 0; reader < 4; reader++ {
		readerWG.Add(1)
		go func() {
			defer readerWG.Done()
			for i := 0; i < 1000; i++ {
				_ = cursor.Checkpoint()
				_ = cursor.ConfirmedThrough()
				runtime.Gosched()
			}
		}()
	}
	confirmWG.Wait()
	readerWG.Wait()
	if cursor.ConfirmedThrough() != 500 {
		t.Fatalf("final confirmed = %d, want 500", cursor.ConfirmedThrough())
	}
}
