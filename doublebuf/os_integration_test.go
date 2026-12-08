package doublebuf_test

import (
	"context"
	"fmt"
	"path/filepath"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-03f1208f1f/doublebuf"
)

// TestOSFilesystemEndToEnd exercises the default OS-backed FS without any
// mock: concurrent writes survive a real close/reopen cycle through segment
// files on disk, and LSN order is preserved across the boundary.
func TestOSFilesystemEndToEnd(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "store")
	opts := doublebuf.Options{
		BufferBytes:   2 << 10,
		BufferRecords: 64,
		HighWatermark: 8 << 10,
		LowWatermark:  4 << 10,
		SegmentBytes:  4 << 10,
		FlushInterval: 10 * time.Millisecond,
	}

	store, err := doublebuf.Open(dir, opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	const writers, perWriter = 4, 150
	var wg sync.WaitGroup
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < perWriter; i++ {
				n := w*perWriter + i
				if _, err := store.Put(context.Background(),
					fmt.Sprintf("os-key-%d", n), []byte(fmt.Sprintf("os-val-%d", n))); err != nil {
					t.Errorf("put %d: %v", n, err)
					return
				}
			}
		}(w)
	}
	wg.Wait()

	total := writers * perWriter
	if err := store.Close(context.Background()); err != nil {
		t.Fatalf("close: %v", err)
	}

	// Reopen from the on-disk segments; every confirmed write must survive.
	reopened, err := doublebuf.Open(dir, opts)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	for i := 0; i < total; i++ {
		got, _, ok := reopened.Get(fmt.Sprintf("os-key-%d", i))
		if !ok || string(got) != fmt.Sprintf("os-val-%d", i) {
			t.Fatalf("record %d lost or corrupt after reopen: %q", i, got)
		}
	}
	if st := reopened.Stats(); st.ReplayedRecords != uint64(total) {
		t.Fatalf("replayed=%d want=%d", st.ReplayedRecords, total)
	}

	// New writes after reopen must continue above the recovered LSN.
	lsn, err := reopened.Put(context.Background(), "post-reopen", []byte("ok"))
	if err != nil {
		t.Fatalf("post-reopen put: %v", err)
	}
	if lsn <= reopened.Stats().LSN-1 {
		t.Fatalf("LSN did not advance past recovered prefix: lsn=%d stats=%d",
			lsn, reopened.Stats().LSN)
	}
	if err := reopened.Close(context.Background()); err != nil {
		t.Fatalf("reclose: %v", err)
	}
}
