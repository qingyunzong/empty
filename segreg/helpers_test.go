package segreg

import (
	"fmt"
	"os"
	"testing"
	"time"
)

func openFDs(t *testing.T) int {
	t.Helper()
	entries, err := os.ReadDir("/proc/self/fd")
	if err != nil {
		t.Skipf("/proc/self/fd unavailable: %v", err)
	}
	return len(entries)
}

func payload(id ID, off int) byte {
	return byte(uint64(id)*7 + uint64(off)*13 + 1)
}

func fillSegment(t *testing.T, seg *Segment, size int) {
	buf := make([]byte, size)
	for i := range buf {
		buf[i] = payload(seg.ID(), i)
	}
	if _, err := seg.WriteAt(buf, 0); err != nil {
		t.Fatalf("write segment %d: %v", seg.ID(), err)
	}
}

func verifyView(t *testing.T, v *View) error {
	segs, err := v.Segments()
	if err != nil {
		return err
	}
	for _, seg := range segs {
		size := seg.Size()
		buf := make([]byte, size)
		if _, err := seg.ReadAt(buf, 0); err != nil {
			return fmt.Errorf("read segment %d in view gen %d: %w", seg.ID(), v.Generation(), err)
		}
		for i, got := range buf {
			if want := payload(seg.ID(), i); got != want {
				return fmt.Errorf("corrupt data segment %d off %d: got %d want %d", seg.ID(), i, got, want)
			}
		}
	}
	return nil
}

func drainQueue(t *testing.T, r *Registry, timeout time.Duration) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if r.RetireQueueLen() == 0 {
			return
		}
		time.Sleep(5 * time.Millisecond)
	}
	if r.RetireQueueLen() != 0 {
		t.Fatalf("retire queue not drained, len=%d", r.RetireQueueLen())
	}
}
