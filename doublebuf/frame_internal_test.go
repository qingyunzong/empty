package doublebuf

import (
	"context"
	"testing"
	"time"
)

func TestFrameRoundTripAndTornTail(t *testing.T) {
	b := &batch{
		id:       7,
		firstLSN: 100,
		recs: []Record{
			{LSN: 100, Key: "alpha", Val: []byte("one")},
			{LSN: 101, Key: "beta", Val: []byte("two-two")},
			{LSN: 102, Key: "g", Val: nil},
		},
	}
	for _, r := range b.recs {
		b.bytes += recordSize(r.Key, r.Val)
	}

	frame, err := encodeFrame(b)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}

	frames, consumed, err := scanFrames(frame)
	if err != nil {
		t.Fatalf("scan clean frame: %v", err)
	}
	if consumed != len(frame) || len(frames) != 1 {
		t.Fatalf("unexpected scan result consumed=%d len=%d frames=%d",
			consumed, len(frame), len(frames))
	}
	got := frames[0]
	if got.batchID != b.id || got.firstLSN != b.firstLSN || len(got.recs) != 3 {
		t.Fatalf("frame header mismatch: %+v", got)
	}
	if string(got.recs[1].Val) != "two-two" || got.recs[1].LSN != 101 {
		t.Fatalf("record mismatch: %+v", got.recs[1])
	}

	// Truncated frames (power loss mid-write) must be rejected at the tail.
	for _, cut := range []int{1, frameHeaderSize, len(frame) - 5, len(frame) - 1} {
		torn := append([]byte(nil), frame[:cut]...)
		parsed, consumed2, scanErr := scanFrames(torn)
		if cut < frameHeaderSize {
			if len(parsed) != 0 || consumed2 != 0 {
				t.Fatalf("cut=%d expected empty tail, got frames=%d consumed=%d",
					cut, len(parsed), consumed2)
			}
			continue
		}
		if scanErr == nil {
			t.Fatalf("cut=%d expected torn error", cut)
		}
		if consumed2 > cut {
			t.Fatalf("cut=%d scanner overran torn data", cut)
		}
	}

	// A bit flip in the payload must fail the CRC.
	corrupt := append([]byte(nil), frame...)
	corrupt[frameHeaderSize] ^= 0xFF
	if _, _, err := scanFrames(corrupt); err == nil {
		t.Fatal("expected checksum failure on corrupt frame")
	}

	// Two intact frames followed by a torn one recover the clean prefix.
	two := append(append([]byte(nil), frame...), frame...)
	two = append(two, frame[:frameHeaderSize+2]...)
	parsed, consumed3, err := scanFrames(two)
	if err == nil || len(parsed) != 2 || consumed3 != 2*len(frame) {
		t.Fatalf("prefix recovery wrong: frames=%d consumed=%d err=%v",
			len(parsed), consumed3, err)
	}
}

func TestMemGateHysteresis(t *testing.T) {
	gate := newMemGate(100, 40)
	ctx := testContext()

	if _, err := gate.acquire(ctx, 60); err != nil {
		t.Fatalf("acquire: %v", err)
	}
	// Crossing the high watermark arms the blocked state. The oversized
	// request waits in a goroutine until the drain below the low watermark.
	got := make(chan error, 1)
	go func() {
		_, err := gate.acquire(ctx, 41)
		got <- err
	}()
	waitForInternal(t, func() bool { return gate.isBlocked() })
	if !gate.isBlocked() {
		t.Fatal("expected blocked state after high watermark breach")
	}

	// Releasing above the low watermark must not reopen the gate.
	gate.release(10) // inUse 60 -> 50, still above the low watermark (40)
	if !gate.isBlocked() {
		t.Fatal("gate reopened above low watermark: hysteresis broken")
	}
	select {
	case err := <-got:
		t.Fatalf("waiter released above low watermark: %v", err)
	default:
	}
	// Dropping below the low watermark reopens it.
	gate.release(20) // inUse 50 -> 30, below the low watermark (40)
	select {
	case err := <-got:
		if err != nil {
			t.Fatalf("blocked acquire: %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("blocked waiter never released below low watermark")
	}
	if gate.isBlocked() {
		t.Fatal("gate stayed blocked below low watermark")
	}
	if usage := gate.usage(); usage != 71 {
		t.Fatalf("usage=%d want 71", usage)
	}

	gate.close()
	if _, err := gate.acquire(ctx, 1); err != ErrStoreClosed {
		t.Fatalf("expected ErrStoreClosed, got %v", err)
	}
}

func TestMemGateContextCancel(t *testing.T) {
	gate := newMemGate(100, 40)
	defer gate.close()
	if _, err := gate.acquire(context.Background(), 90); err != nil {
		t.Fatalf("acquire: %v", err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	errCh := make(chan error, 1)
	go func() {
		_, err := gate.acquire(ctx, 20)
		errCh <- err
	}()
	waitForInternal(t, func() bool { return gate.isBlocked() })
	cancel()
	select {
	case err := <-errCh:
		if err != context.Canceled {
			t.Fatalf("expected context.Canceled, got %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("cancelled waiter never woke up")
	}
	// The cancelled charge must not have been admitted.
	if usage := gate.usage(); usage != 90 {
		t.Fatalf("usage=%d want 90 (cancelled charge leaked)", usage)
	}
}

func waitForInternal(t *testing.T, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if cond() {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatal("condition not met")
}
