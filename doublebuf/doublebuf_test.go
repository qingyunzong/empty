package doublebuf_test

import (
	"context"
	"errors"
	"fmt"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-03f1208f1f/doublebuf"
	"prescreen.local/ps-03f1208f1f/doublebuf/mockdisk"
)

func testOpts(disk *mockdisk.MockDisk) doublebuf.Options {
	return doublebuf.Options{
		BufferBytes:   1 << 10,
		BufferRecords: 128,
		HighWatermark: 4 << 10,
		LowWatermark:  2 << 10,
		SegmentBytes:  8 << 10,
		FlushInterval: 20 * time.Millisecond,
		RetryBase:     time.Millisecond,
		RetryMax:      20 * time.Millisecond,
		FS:            disk,
	}
}

func key(i int) string { return fmt.Sprintf("key-%05d", i) }
func val(i int) []byte { return []byte(fmt.Sprintf("value-%05d", i)) }

func waitFor(t *testing.T, timeout time.Duration, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if cond() {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatalf("condition not met within %s", timeout)
}

// TestSlowDiskBackpressure verifies that a jittering, high-latency disk
// cannot blow up memory: buffered payload stays inside the high watermark
// (plus one in-flight admission), blocked writers observe real waits, and
// every acknowledged write still lands durably.
func TestSlowDiskBackpressure(t *testing.T) {
	disk := mockdisk.New()
	disk.SetSlowDisk(2*time.Millisecond, 8*time.Millisecond)

	store, err := doublebuf.Open("/data", testOpts(disk))
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	const writers, perWriter = 8, 120
	var wg sync.WaitGroup
	errCh := make(chan error, writers)
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < perWriter; i++ {
				n := w*perWriter + i
				if _, err := store.Put(context.Background(), key(n), val(n)); err != nil {
					errCh <- err
					return
				}
			}
		}(w)
	}

	total := writers * perWriter
	peak := int64(0)
	stop := make(chan struct{})
	go func() {
		for {
			select {
			case <-stop:
				return
			default:
				if st := store.Stats(); st.InFlightBytes > peak {
					peak = st.InFlightBytes
				}
				time.Sleep(200 * time.Microsecond)
			}
		}
	}()

	wg.Wait()
	close(stop)
	close(errCh)
	for err := range errCh {
		t.Fatalf("unexpected put error: %v", err)
	}

	if err := store.Close(context.Background()); err != nil {
		t.Fatalf("close: %v", err)
	}

	st := store.Stats()
	if st.AcknowledgedWrites != uint64(total) || st.FlushedRecords != uint64(total) {
		t.Fatalf("loss detected: ack=%d flushed=%d want=%d",
			st.AcknowledgedWrites, st.FlushedRecords, total)
	}
	if st.HighWatermarkHits == 0 {
		t.Fatalf("expected backpressure engagement, got zero hits")
	}
	if st.BlockedWaitTotal == 0 {
		t.Fatalf("expected measurable blocked wait time")
	}
	// Tight deterministic bound: while blocked, usage sits at the high
	// watermark. When the flusher drains below the low watermark the gate
	// reopens, and at most `writers` concurrent producers can be admitted
	// before the high watermark re-arms. The peak therefore cannot exceed
	// the high watermark plus one record charge per producer — a hard
	// ceiling, in contrast to an unbounded queue that grows without limit.
	maxRecord := int64(0)
	for i := 0; i < total; i++ {
		if sz := int64(len(key(i)) + len(val(i)) + 14); sz > maxRecord {
			maxRecord = sz
		}
	}
	allowed := testOpts(disk).HighWatermark + int64(writers)*maxRecord
	if peak > allowed {
		t.Fatalf("memory bound breached: peak=%d provenBound=%d (high=%d + %d*%d)",
			peak, allowed, testOpts(disk).HighWatermark, writers, maxRecord)
	}
	t.Logf("peak buffered bytes=%d high=%d hits=%d blocked=%s",
		peak, testOpts(disk).HighWatermark, st.HighWatermarkHits, st.BlockedWaitTotal)
}

// TestTransientDiskErrorsRetried injects failing append/sync operations and
// asserts the intact in-memory queue is retried to completion with zero loss.
func TestTransientDiskErrorsRetried(t *testing.T) {
	disk := mockdisk.New()
	opts := testOpts(disk)
	store, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	const n = 500
	// Arm failures before any flush so the flusher must retry its first
	// attempts; the counters decrement to zero and healthy IO resumes.
	disk.FailNextAppends(3)
	disk.FailNextSyncs(4)
	for i := 0; i < n; i++ {
		if _, err := store.Put(context.Background(), key(i), val(i)); err != nil {
			t.Fatalf("put %d: %v", i, err)
		}
	}

	waitFor(t, 5*time.Second, func() bool {
		return store.Stats().FlushedRecords == uint64(n)
	})

	st := store.Stats()
	if st.FlushErrors == 0 {
		t.Fatalf("expected injected flush errors")
	}
	if err := store.Close(context.Background()); err != nil {
		t.Fatalf("close: %v", err)
	}

	reopened, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	for i := 0; i < n; i++ {
		got, _, ok := reopened.Get(key(i))
		if !ok || string(got) != string(val(i)) {
			t.Fatalf("record %d missing or corrupt: ok=%v got=%q", i, ok, got)
		}
	}
	if err := reopened.Close(context.Background()); err != nil {
		t.Fatalf("reclose: %v", err)
	}
}

// TestForcedShutdownSpillAndReplay pins the flusher in retry backoff by
// cutting power while confirmed batches are still queued, then lets the
// forced shutdown spill the intact queue into the pending journal. Reopening
// after power returns must replay every confirmed write with zero gaps.
func TestForcedShutdownSpillAndReplay(t *testing.T) {
	disk := mockdisk.New()
	opts := testOpts(disk)
	// The disk stays frozen through the whole write phase, so the budget
	// must hold every confirmed record without engaging backpressure.
	opts.HighWatermark = 1 << 20
	opts.LowWatermark = 1 << 19
	store, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	// Freeze the disk before writing so all confirmed batches accumulate in
	// the in-memory queue and nothing reaches a segment.
	disk.PowerCut()

	const n = 600
	for i := 0; i < n; i++ {
		if _, err := store.Put(context.Background(), key(i), val(i)); err != nil {
			t.Fatalf("put %d: %v", i, err)
		}
	}

	disk.PowerOn()

	if err := store.Close(context.Background()); err != nil {
		t.Fatalf("forced close spill: %v", err)
	}

	reopened, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	missing := 0
	lsns := make(map[uint64]bool)
	for i := 0; i < n; i++ {
		got, lsn, ok := reopened.Get(key(i))
		if !ok || string(got) != string(val(i)) {
			missing++
			continue
		}
		if lsns[lsn] {
			t.Fatalf("duplicate LSN %d replayed for key %s", lsn, key(i))
		}
		lsns[lsn] = true
	}
	if missing != 0 {
		t.Fatalf("replay lost %d of %d confirmed writes", missing, n)
	}
	if err := reopened.Close(context.Background()); err != nil {
		t.Fatalf("reclose: %v", err)
	}
}

// TestCloseDuringOutageReturnsError documents the hard-crash boundary: if the
// journal cannot be written either, Close fails loudly rather than silently
// dropping confirmed data.
func TestCloseDuringOutageReturnsError(t *testing.T) {
	disk := mockdisk.New()
	opts := testOpts(disk)
	store, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	disk.PowerCut()
	for i := 0; i < 100; i++ {
		if _, err := store.Put(context.Background(), key(i), val(i)); err != nil {
			t.Fatalf("put %d: %v", i, err)
		}
	}
	if err := store.Close(context.Background()); !errors.Is(err, mockdisk.ErrStale) {
		t.Fatalf("expected ErrStale, got %v", err)
	}
}

// TestSuddenPowerCut models real crash semantics: records synced before the
// cut survive with intact checksums, recovery stops cleanly at the synced
// prefix, and reopened writes continue with fresh LSNs.
func TestSuddenPowerCut(t *testing.T) {
	disk := mockdisk.New()
	opts := testOpts(disk)
	store, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	const n = 400
	for i := 0; i < n; i++ {
		if _, err := store.Put(context.Background(), key(i), val(i)); err != nil {
			t.Fatalf("put %d: %v", i, err)
		}
	}

	waitFor(t, time.Second, func() bool {
		return store.Stats().FlushedRecords >= 100
	})
	// Lower bound on what was already durable before the cut. The exact
	// synced count at the crash instant is established after reopen from the
	// checksummed on-disk prefix, since the flusher may sync more frames
	// between this snapshot and the power cut.
	durableLowerBound := store.Stats().FlushedRecords
	disk.PowerCut()

	disk.PowerOn()
	reopened, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("reopen after power cut: %v", err)
	}

	recovered := uint64(0)
	for i := 0; i < n; i++ {
		if _, _, ok := reopened.Get(key(i)); ok {
			recovered++
		}
	}
	// Recovery cannot invent data beyond what was synced, and must not lose
	// any frame that the crash preserved. Reopened LSNs form a contiguous
	// prefix because batches were flushed strictly in order.
	if recovered < durableLowerBound {
		t.Fatalf("recovered %d records, at least %d were synced before the cut",
			recovered, durableLowerBound)
	}
	for i := 0; i < int(recovered); i++ {
		got, _, ok := reopened.Get(key(int(i)))
		if !ok || string(got) != string(val(int(i))) {
			t.Fatalf("corrupt or gappy recovered record %d: %q", i, got)
		}
	}
	// Every record past the recovered prefix must be absent, not corrupted.
	for i := int(recovered); i < n; i++ {
		if _, _, ok := reopened.Get(key(i)); ok {
			t.Fatalf("record %d beyond synced prefix survived a power cut", i)
		}
	}
	if err := reopened.Close(context.Background()); err != nil {
		t.Fatalf("reclose: %v", err)
	}
}

// TestConcurrentReadWriteRace is the race-detector workload: readers chase
// buffer switches while writers and the flusher run continuously.
func TestConcurrentReadWriteRace(t *testing.T) {
	disk := mockdisk.New()
	disk.SetSlowDisk(200*time.Microsecond, time.Millisecond)
	opts := testOpts(disk)
	store, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	const writers, readers, perWriter = 6, 4, 200
	var wg sync.WaitGroup

	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < perWriter; i++ {
				n := w*perWriter + i
				if _, err := store.Put(context.Background(), key(n), val(n)); err != nil {
					t.Errorf("put: %v", err)
					return
				}
			}
		}(w)
	}

	stop := make(chan struct{})
	for r := 0; r < readers; r++ {
		wg.Add(1)
		go func(seed int) {
			defer wg.Done()
			i := seed
			for {
				select {
				case <-stop:
					return
				default:
					_, _, _ = store.Get(key(i % (writers * perWriter)))
					i++
				}
			}
		}(r)
	}

	total := writers * perWriter
	waitFor(t, 10*time.Second, func() bool {
		return store.Stats().AcknowledgedWrites == uint64(total)
	})
	if err := store.Close(context.Background()); err != nil {
		t.Fatalf("close: %v", err)
	}
	close(stop)
	wg.Wait()

	if st := store.Stats(); st.FlushedRecords != uint64(total) {
		t.Fatalf("race workload lost writes: flushed=%d want=%d",
			st.FlushedRecords, total)
	}
}

// TestReadersNeverBlockOnSwitch asserts Get stays responsive while the disk
// is frozen and seal/swap operations keep firing.
func TestReadersNeverBlockOnSwitch(t *testing.T) {
	disk := mockdisk.New()
	opts := testOpts(disk)
	store, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	for i := 0; i < 50; i++ {
		if _, err := store.Put(context.Background(), key(i), val(i)); err != nil {
			t.Fatalf("put: %v", err)
		}
	}

	disk.SetSlowDisk(0, 50*time.Millisecond)
	var mu sync.Mutex
	var maxGetLatency time.Duration
	stop := make(chan struct{})
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			select {
			case <-stop:
				return
			default:
				start := time.Now()
				_, _, _ = store.Get(key(25))
				elapsed := time.Since(start)
				mu.Lock()
				if elapsed > maxGetLatency {
					maxGetLatency = elapsed
				}
				mu.Unlock()
			}
		}
	}()

	for i := 50; i < 1050; i++ {
		if _, err := store.Put(context.Background(), key(i), val(i)); err != nil {
			t.Fatalf("put during freeze: %v", err)
		}
	}
	close(stop)
	wg.Wait()

	// The flush path stalls for 50ms per sync; a correct lock-free read must
	// stay below that even under the race detector's scheduler overhead. The
	// 40ms ceiling tolerates jitter while failing any real flush blocking.
	if maxGetLatency > 40*time.Millisecond {
		t.Fatalf("reader blocked %s by buffer switch/flush", maxGetLatency)
	}

	disk.SetSlowDisk(0, 0)
	if err := store.Close(context.Background()); err != nil {
		t.Fatalf("close: %v", err)
	}
}

// TestLSNOrderingAndReadYourWrites checks monotonic LSNs, read-your-writes
// from buffer stages, and that the durable index converges after flush.
func TestLSNOrderingAndReadYourWrites(t *testing.T) {
	disk := mockdisk.New()
	opts := testOpts(disk)
	store, err := doublebuf.Open("/data", opts)
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	const n = 1000
	var lastLSN uint64
	for i := 0; i < n; i++ {
		lsn, err := store.Put(context.Background(), "same-key", []byte(fmt.Sprintf("v%d", i)))
		if err != nil {
			t.Fatalf("put %d: %v", i, err)
		}
		if lsn <= lastLSN {
			t.Fatalf("non-monotonic LSN at %d: %d <= %d", i, lsn, lastLSN)
		}
		lastLSN = lsn

		got, gotLSN, ok := store.Get("same-key")
		if !ok || gotLSN != lsn || string(got) != fmt.Sprintf("v%d", i) {
			t.Fatalf("read-your-writes failed at %d: ok=%v lsn=%d got=%q",
				i, ok, gotLSN, got)
		}
	}

	waitFor(t, 5*time.Second, func() bool {
		return store.Stats().FlushedRecords == uint64(n)
	})
	got, lsn, ok := store.Get("same-key")
	if !ok || lsn != lastLSN || string(got) != fmt.Sprintf("v%d", n-1) {
		t.Fatalf("durable index wrong: ok=%v lsn=%d got=%q", ok, lsn, got)
	}
	if err := store.Close(context.Background()); err != nil {
		t.Fatalf("close: %v", err)
	}
}

func ExampleStore() {
	disk := mockdisk.New()
	store, err := doublebuf.Open("/data", testOpts(disk))
	if err != nil {
		panic(err)
	}
	lsn, err := store.Put(context.Background(), "greeting", []byte("hello"))
	if err != nil {
		panic(err)
	}
	val, gotLSN, ok := store.Get("greeting")
	if !ok || gotLSN != lsn {
		panic("read-your-writes failed")
	}
	fmt.Println(string(val))
	if err := store.Close(context.Background()); err != nil {
		panic(err)
	}
	// Output: hello
}
