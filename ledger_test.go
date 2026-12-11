package dedup

import (
	"bufio"
	"encoding/binary"
	"errors"
	"fmt"
	"math/rand"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func openTest(t *testing.T, dir string, opts ...Option) *Ledger {
	t.Helper()
	opts = append([]Option{WithSweepInterval(0)}, opts...)
	l, err := Open(dir, opts...)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() {
		if err := l.Close(); err != nil {
			t.Errorf("Close: %v", err)
		}
	})
	return l
}

func TestAllowDuplicateAndReopen(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	exp := now.Add(time.Hour)

	l := openTest(t, dir, WithClock(func() time.Time { return now }))
	ok, err := l.Allow("order:1", exp)
	if err != nil || !ok {
		t.Fatalf("Allow first = %v, %v", ok, err)
	}
	ok, err = l.Allow("order:1", exp)
	if err != nil || ok {
		t.Fatalf("Allow duplicate = %v, %v", ok, err)
	}
	if !l.Seen("order:1") {
		t.Fatal("key should be live")
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatal(err)
	}
	defer l2.Close()
	if !l2.Seen("order:1") {
		t.Fatal("key was not recovered")
	}
	ok, err = l2.Allow("order:1", exp)
	if err != nil || ok {
		t.Fatalf("recovered duplicate = %v, %v", ok, err)
	}
}

func TestExpirationAndRenew(t *testing.T) {
	dir := t.TempDir()
	base := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return base }))

	ok, err := l.AllowAt("k", base.Add(time.Minute), base)
	if err != nil || !ok {
		t.Fatalf("Allow = %v, %v", ok, err)
	}
	ok, err = l.AllowAt("k", base.Add(2*time.Minute), base.Add(time.Minute))
	if err != nil || !ok {
		t.Fatalf("expired Allow = %v, %v", ok, err)
	}
	if _, err := l.Renew("k", base.Add(5*time.Minute)); err != nil {
		t.Fatal(err)
	}
	if !l.SeenAt("k", base.Add(4*time.Minute)) {
		t.Fatal("renewed key should be live")
	}
	if l.SeenAt("k", base.Add(5*time.Minute)) {
		t.Fatal("key should expire at its deadline")
	}
	if got := l.Sweep(base.Add(5 * time.Minute)); got != 1 {
		t.Fatalf("Sweep = %d, want 1", got)
	}
}

func TestDeletePersistsTombstone(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }))
	if ok, err := l.Allow("k", now.Add(time.Hour)); err != nil || !ok {
		t.Fatal(ok, err)
	}
	if ok, err := l.Delete("k"); err != nil || !ok {
		t.Fatal(ok, err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatal(err)
	}
	defer l2.Close()
	if l2.Seen("k") {
		t.Fatal("deleted key was resurrected")
	}
	if ok, err := l2.Allow("k", now.Add(time.Hour)); err != nil || !ok {
		t.Fatal(ok, err)
	}
}

func TestConcurrentSameKeyExactlyOneWinner(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }))

	const workers = 128
	var winners atomic.Int64
	var wg sync.WaitGroup
	start := make(chan struct{})
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			<-start
			ok, err := l.Allow("same-key", now.Add(time.Hour))
			if err != nil {
				t.Errorf("Allow: %v", err)
				return
			}
			if ok {
				winners.Add(1)
			}
		}()
	}
	close(start)
	wg.Wait()
	if got := winners.Load(); got != 1 {
		t.Fatalf("winners = %d, want 1", got)
	}
}

func TestConcurrentDistinctKeysAndSweep(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }))

	const workers = 32
	const perWorker = 2000
	var wg sync.WaitGroup
	start := make(chan struct{})
	for w := 0; w < workers; w++ {
		w := w
		wg.Add(1)
		go func() {
			defer wg.Done()
			<-start
			for i := 0; i < perWorker; i++ {
				key := fmt.Sprintf("w%d:%d", w, i)
				ok, err := l.Allow(key, now.Add(time.Hour))
				if err != nil || !ok {
					t.Errorf("Allow(%s) = %v, %v", key, ok, err)
					return
				}
				if !l.SeenAt(key, now) {
					t.Errorf("key %s missing immediately after Allow", key)
					return
				}
			}
		}()
	}
	close(start)
	wg.Wait()
	if got := l.Len(); got != workers*perWorker {
		t.Fatalf("Len = %d, want %d", got, workers*perWorker)
	}
	if got := l.Sweep(now.Add(time.Hour)); got != workers*perWorker {
		t.Fatalf("Sweep = %d, want %d", got, workers*perWorker)
	}
	if got := l.Len(); got != 0 {
		t.Fatalf("Len after sweep = %d", got)
	}
}

func TestSweepNeverEvictsLiveRenewedKey(t *testing.T) {
	dir := t.TempDir()
	base := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return base }))
	if ok, err := l.AllowAt("active", base.Add(1000*time.Minute), base); err != nil || !ok {
		t.Fatal(ok, err)
	}

	var wg sync.WaitGroup
	wg.Add(2)
	go func() {
		defer wg.Done()
		for i := 1; i <= 200; i++ {
			if _, err := l.Renew("active", base.Add(time.Duration(1000+i)*time.Minute)); err != nil {
				t.Errorf("Renew: %v", err)
				return
			}
		}
	}()
	go func() {
		defer wg.Done()
		for i := 0; i < 200; i++ {
			l.Sweep(base.Add(time.Duration(i) * time.Minute))
		}
	}()
	wg.Wait()
	if !l.SeenAt("active", base.Add(9*time.Minute)) {
		t.Fatal("live key was evicted by a stale heap node")
	}
}

func TestCorruptWALTailRecovery(t *testing.T) {
	cases := []struct {
		name string
		tail []byte
	}{
		{"garbage", []byte("this is not a wal frame")},
		{"partial-header", []byte{1, 2, 3}},
		{"partial-payload", func() []byte {
			b := make([]byte, 8)
			binary.LittleEndian.PutUint32(b[0:4], 1000)
			binary.LittleEndian.PutUint32(b[4:8], 1234)
			return append(b, 1, 2, 3, 4, 5)
		}()},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			dir := t.TempDir()
			now := time.Unix(1_800_000_000, 0)
			l := openTest(t, dir, WithClock(func() time.Time { return now }))
			for i := 0; i < 100; i++ {
				key := fmt.Sprintf("key-%03d", i)
				if ok, err := l.Allow(key, now.Add(time.Hour)); err != nil || !ok {
					t.Fatal(ok, err)
				}
			}
			if err := l.Close(); err != nil {
				t.Fatal(err)
			}
			f, err := os.OpenFile(filepath.Join(dir, walFileName), os.O_WRONLY|os.O_APPEND, 0)
			if err != nil {
				t.Fatal(err)
			}
			if _, err := f.Write(tc.tail); err != nil {
				t.Fatal(err)
			}
			if err := f.Close(); err != nil {
				t.Fatal(err)
			}

			l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
			if err != nil {
				t.Fatalf("open after corrupt tail: %v", err)
			}
			defer l2.Close()
			if l2.recovery.TruncatedTailBytes <= 0 {
				t.Fatal("expected truncated tail to be reported")
			}
			for i := 0; i < 100; i++ {
				key := fmt.Sprintf("key-%03d", i)
				if !l2.Seen(key) {
					t.Fatalf("lost key %s", key)
				}
			}
			if ok, err := l2.Allow("after-corruption", now.Add(time.Hour)); err != nil || !ok {
				t.Fatal(ok, err)
			}
		})
	}
}

func TestSnapshotCompactionRecovery(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }))

	for i := 0; i < 500; i++ {
		key := fmt.Sprintf("before:%d", i)
		if ok, err := l.Allow(key, now.Add(time.Hour)); err != nil || !ok {
			t.Fatal(ok, err)
		}
	}
	if ok, err := l.Delete("before:7"); err != nil || !ok {
		t.Fatal(ok, err)
	}
	if err := l.Compact(); err != nil {
		t.Fatalf("Compact: %v", err)
	}
	for i := 0; i < 100; i++ {
		key := fmt.Sprintf("after:%d", i)
		if ok, err := l.Allow(key, now.Add(time.Hour)); err != nil || !ok {
			t.Fatal(ok, err)
		}
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatal(err)
	}
	defer l2.Close()
	for i := 0; i < 500; i++ {
		key := fmt.Sprintf("before:%d", i)
		seen := l2.Seen(key)
		if i == 7 {
			if seen {
				t.Fatal("deleted key survived compaction")
			}
		} else if !seen {
			t.Fatalf("lost key %s", key)
		}
	}
	for i := 0; i < 100; i++ {
		key := fmt.Sprintf("after:%d", i)
		if !l2.Seen(key) {
			t.Fatalf("lost post-compaction key %s", key)
		}
	}
}

func TestSnapshotFallbackWhenCurrentCorrupt(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }))
	for i := 0; i < 100; i++ {
		if ok, err := l.Allow(fmt.Sprintf("old:%d", i), now.Add(time.Hour)); err != nil || !ok {
			t.Fatal(ok, err)
		}
	}
	if err := l.Compact(); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 100; i++ {
		if ok, err := l.Allow(fmt.Sprintf("new:%d", i), now.Add(time.Hour)); err != nil || !ok {
			t.Fatal(ok, err)
		}
	}
	if err := l.Compact(); err != nil {
		t.Fatal(err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	if err := os.WriteFile(snapshotPath(dir), []byte("broken"), 0o600); err != nil {
		t.Fatal(err)
	}
	l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatalf("fallback open: %v", err)
	}
	defer l2.Close()
	for i := 0; i < 100; i++ {
		if !l2.Seen(fmt.Sprintf("old:%d", i)) {
			t.Fatalf("lost old key %d", i)
		}
		if !l2.Seen(fmt.Sprintf("new:%d", i)) {
			t.Fatalf("lost new key %d", i)
		}
	}
}

func TestSnapshotLossRebuildsFromFullWAL(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }))
	for i := 0; i < 100; i++ {
		if ok, err := l.Allow(fmt.Sprintf("old:%d", i), now.Add(time.Hour)); err != nil || !ok {
			t.Fatal(ok, err)
		}
	}
	if err := l.Compact(); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 50; i++ {
		if ok, err := l.Allow(fmt.Sprintf("new:%d", i), now.Add(time.Hour)); err != nil || !ok {
			t.Fatal(ok, err)
		}
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	if err := os.WriteFile(snapshotPath(dir), []byte("broken"), 0o600); err != nil {
		t.Fatal(err)
	}
	l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatalf("full-WAL rebuild: %v", err)
	}
	defer l2.Close()
	for i := 0; i < 100; i++ {
		if !l2.Seen(fmt.Sprintf("old:%d", i)) {
			t.Fatalf("lost old key %d", i)
		}
	}
	for i := 0; i < 50; i++ {
		if !l2.Seen(fmt.Sprintf("new:%d", i)) {
			t.Fatalf("lost new key %d", i)
		}
	}
}

func TestConcurrentWritesAndCompaction(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }), WithAck(AckBuffered))

	const workers = 24
	const perWorker = 300
	var wg sync.WaitGroup
	start := make(chan struct{})
	stopCompact := make(chan struct{})
	var compactErr error
	var compactWG sync.WaitGroup
	compactWG.Add(1)
	go func() {
		defer compactWG.Done()
		for {
			select {
			case <-stopCompact:
				return
			default:
				if err := l.Compact(); err != nil {
					compactErr = err
					return
				}
			}
		}
	}()
	for w := 0; w < workers; w++ {
		w := w
		wg.Add(1)
		go func() {
			defer wg.Done()
			<-start
			for i := 0; i < perWorker; i++ {
				key := fmt.Sprintf("concurrent:%d:%d", w, i)
				if ok, err := l.AllowAt(key, now.Add(time.Hour), now); err != nil || !ok {
					t.Errorf("Allow(%s) = %v, %v", key, ok, err)
					return
				}
			}
		}()
	}
	close(start)
	wg.Wait()
	close(stopCompact)
	compactWG.Wait()
	if compactErr != nil {
		t.Fatalf("Compact: %v", compactErr)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatal(err)
	}
	defer l2.Close()
	for w := 0; w < workers; w++ {
		for i := 0; i < perWorker; i++ {
			key := fmt.Sprintf("concurrent:%d:%d", w, i)
			if !l2.Seen(key) {
				t.Fatalf("lost key %s", key)
			}
		}
	}
}

func TestCloseWhileWriters(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }), WithAck(AckBuffered))

	const workers = 16
	var wg sync.WaitGroup
	var acceptedMu sync.Mutex
	accepted := make(map[string]struct{})
	for w := 0; w < workers; w++ {
		w := w
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; ; i++ {
				key := fmt.Sprintf("close:%d:%d", w, i)
				ok, err := l.AllowAt(key, now.Add(time.Hour), now)
				if err != nil {
					if !errors.Is(err, ErrClosed) {
						t.Errorf("Allow after close: %v", err)
					}
					return
				}
				if ok {
					acceptedMu.Lock()
					accepted[key] = struct{}{}
					acceptedMu.Unlock()
				}
			}
		}()
	}
	time.Sleep(20 * time.Millisecond)
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}
	wg.Wait()

	l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatal(err)
	}
	defer l2.Close()
	acceptedMu.Lock()
	defer acceptedMu.Unlock()
	if len(accepted) == 0 {
		t.Fatal("no writer made progress")
	}
	for key := range accepted {
		if !l2.Seen(key) {
			t.Fatalf("accepted key %s lost on close", key)
		}
	}
}

func TestAllowBatchExactlyOnceAndPersists(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l := openTest(t, dir, WithClock(func() time.Time { return now }))

	items := make([]BatchItem, 0, 1002)
	for i := 0; i < 1000; i++ {
		items = append(items, BatchItem{
			Key:       fmt.Sprintf("batch:%d", i),
			ExpiresAt: now.Add(time.Hour),
		})
	}
	items = append(items,
		BatchItem{Key: "batch:0", ExpiresAt: now.Add(time.Hour)},
		BatchItem{Key: "batch:1", ExpiresAt: now.Add(time.Hour)},
	)
	got, err := l.AllowBatchAt(items, now)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != len(items) {
		t.Fatalf("result length = %d", len(got))
	}
	for i := 0; i < 1000; i++ {
		if !got[i] {
			t.Fatalf("item %d was not accepted", i)
		}
	}
	if got[1000] || got[1001] {
		t.Fatal("duplicate key inside batch was accepted")
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	l2, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatal(err)
	}
	defer l2.Close()
	for i := 0; i < 1000; i++ {
		key := fmt.Sprintf("batch:%d", i)
		if !l2.Seen(key) {
			t.Fatalf("batch key %s missing after reopen", key)
		}
		if ok, err := l2.Allow(key, now.Add(time.Hour)); err != nil || ok {
			t.Fatalf("batch key accepted twice: %v, %v", ok, err)
		}
	}
}

func TestZeroExpirationMeansNoExpiry(t *testing.T) {
	l := openTest(t, t.TempDir())
	if ok, err := l.Allow("forever", time.Time{}); err != nil || !ok {
		t.Fatal(ok, err)
	}
	if !l.SeenAt("forever", time.Unix(1<<40, 0)) {
		t.Fatal("zero expiration should not expire")
	}
	if got := l.Sweep(time.Unix(1<<40, 0)); got != 0 {
		t.Fatalf("swept %d no-expiry keys", got)
	}
}

func TestRandomizedModelAndRestarts(t *testing.T) {
	dir := t.TempDir()
	now := time.Unix(1_800_000_000, 0)
	clock := func() time.Time { return now }
	l, err := Open(dir, WithSweepInterval(0), WithAck(AckBuffered), WithClock(clock))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if l != nil {
			_ = l.Close()
		}
	})

	model := make(map[string]int64)
	isLive := func(key string) bool {
		exp, ok := model[key]
		return ok && exp > now.UnixNano()
	}
	reopen := func() {
		t.Helper()
		if err := l.Close(); err != nil {
			t.Fatal(err)
		}
		l, err = Open(dir, WithSweepInterval(0), WithAck(AckBuffered), WithClock(clock))
		if err != nil {
			t.Fatal(err)
		}
	}

	rng := rand.New(rand.NewSource(20261212))
	for step := 0; step < 4000; step++ {
		now = now.Add(time.Duration(rng.Intn(4)) * time.Second)
		key := fmt.Sprintf("model:%d", rng.Intn(200))
		switch rng.Intn(10) {
		case 0, 1, 2, 3, 4:
			exp := now.Add(time.Duration(rng.Intn(120)-20) * time.Second).UnixNano()
			want := !isLive(key)
			got, err := l.AllowAt(key, time.Unix(0, exp), now)
			if err != nil || got != want {
				t.Fatalf("step %d AllowAt(%s) = %v, %v; want %v", step, key, got, err, want)
			}
			if got {
				model[key] = exp
			}
		case 5:
			exp := now.Add(time.Duration(rng.Intn(180)) * time.Second).UnixNano()
			old, ok := model[key]
			want := ok && old > now.UnixNano()
			got, err := l.Renew(key, time.Unix(0, exp))
			if err != nil || got != want {
				t.Fatalf("step %d Renew(%s) = %v, %v; want %v", step, key, got, err, want)
			}
			if want && exp > old {
				model[key] = exp
			}
		case 6:
			_, ok := model[key]
			got, err := l.Delete(key)
			if err != nil || got != ok {
				t.Fatalf("step %d Delete(%s) = %v, %v; want %v", step, key, got, err, ok)
			}
			delete(model, key)
		case 7:
			l.Sweep(now)
			for k, exp := range model {
				if exp <= now.UnixNano() {
					delete(model, k)
				}
			}
		case 8:
			want := 0
			for k, exp := range model {
				if exp > now.UnixNano() {
					want++
				} else {
					delete(model, k)
				}
			}
			if got := l.Len(); got != want {
				t.Fatalf("step %d Len = %d, want %d", step, got, want)
			}
		case 9:
			if err := l.Compact(); err != nil {
				t.Fatalf("step %d Compact: %v", step, err)
			}
			for k, exp := range model {
				if exp <= now.UnixNano() {
					delete(model, k)
				}
			}
		}

		for _, k := range []string{key, fmt.Sprintf("model:%d", rng.Intn(200))} {
			want := isLive(k)
			if got := l.SeenAt(k, now); got != want {
				t.Fatalf("step %d SeenAt(%s) = %v, want %v", step, k, got, want)
			}
		}
		if step%400 == 399 {
			reopen()
			for k, exp := range model {
				if got := l.SeenAt(k, now); got != (exp > now.UnixNano()) {
					t.Fatalf("step %d after reopen SeenAt(%s) = %v, exp=%d", step, k, got, exp)
				}
			}
		}
	}
}

func TestLockPreventsSecondOpen(t *testing.T) {
	dir := t.TempDir()
	l := openTest(t, dir)
	if _, err := Open(dir, WithSweepInterval(0)); !errors.Is(err, ErrLocked) {
		t.Fatalf("second Open error = %v, want ErrLocked", err)
	}
	_ = l
}

func TestHelperKilledProcess(t *testing.T) {
	if os.Getenv("DEDUP_HELPER_PROCESS") != "1" {
		return
	}
	dir := os.Getenv("DEDUP_HELPER_DIR")
	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		fmt.Println("ERROR", err)
		os.Exit(2)
	}
	if os.Getenv("DEDUP_HELPER_STREAM") == "1" {
		for i := 0; ; i++ {
			ok, err := l.Allow(fmt.Sprintf("stream:%d", i), now.Add(time.Hour))
			if err != nil || !ok {
				fmt.Println("ERROR", i, ok, err)
				os.Exit(3)
			}
			fmt.Printf("ACK %d\n", i)
		}
	}
	for i := 0; i < 100; i++ {
		ok, err := l.Allow(fmt.Sprintf("kill:%d", i), now.Add(time.Hour))
		if err != nil || !ok {
			fmt.Println("ERROR", i, ok, err)
			os.Exit(3)
		}
	}
	fmt.Println("READY")
	for {
		time.Sleep(time.Hour)
	}
}

func TestKilledProcessMidStream(t *testing.T) {
	dir := t.TempDir()
	cmd := exec.Command(os.Args[0], "-test.run=TestHelperKilledProcess", "-test.v")
	cmd.Env = append(os.Environ(),
		"DEDUP_HELPER_PROCESS=1",
		"DEDUP_HELPER_STREAM=1",
		"DEDUP_HELPER_DIR="+dir,
	)
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	sc := bufio.NewScanner(out)
	acked := 0
	for sc.Scan() {
		line := sc.Text()
		if strings.HasPrefix(line, "ACK ") {
			acked++
			if acked == 300 {
				break
			}
		}
	}
	if acked != 300 {
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		t.Fatalf("received %d acknowledgements", acked)
	}
	if err := cmd.Process.Kill(); err != nil {
		t.Fatal(err)
	}
	_ = cmd.Wait()

	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	for i := 0; i < acked; i++ {
		key := fmt.Sprintf("stream:%d", i)
		if !l.Seen(key) {
			t.Fatalf("lost acknowledged key %s", key)
		}
		if ok, err := l.Allow(key, now.Add(time.Hour)); err != nil || ok {
			t.Fatalf("duplicate accepted for %s after kill: %v, %v", key, ok, err)
		}
	}
}

func TestKilledProcessRecovery(t *testing.T) {
	dir := t.TempDir()
	cmd := exec.Command(os.Args[0], "-test.run=TestHelperKilledProcess", "-test.v")
	cmd.Env = append(os.Environ(),
		"DEDUP_HELPER_PROCESS=1",
		"DEDUP_HELPER_DIR="+dir,
	)
	out, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	sc := bufio.NewScanner(out)
	ready := false
	for sc.Scan() {
		if strings.Contains(sc.Text(), "READY") {
			ready = true
			break
		}
	}
	if !ready {
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		t.Fatal("helper did not become ready")
	}
	if err := cmd.Process.Kill(); err != nil {
		t.Fatal(err)
	}
	_ = cmd.Wait()

	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0), WithClock(func() time.Time { return now }))
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	for i := 0; i < 100; i++ {
		key := fmt.Sprintf("kill:%d", i)
		if !l.Seen(key) {
			t.Fatalf("lost acknowledged key %s after SIGKILL", key)
		}
		if ok, err := l.Allow(key, now.Add(time.Hour)); err != nil || ok {
			t.Fatalf("duplicate accepted after SIGKILL: %v, %v", ok, err)
		}
	}
}

func BenchmarkSeenParallel(b *testing.B) {
	dir := b.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0), WithAck(AckBuffered))
	if err != nil {
		b.Fatal(err)
	}
	defer l.Close()
	for i := 0; i < 100_000; i++ {
		if ok, err := l.AllowAt(fmt.Sprintf("bench:%d", i), now.Add(time.Hour), now); err != nil || !ok {
			b.Fatal(ok, err)
		}
	}
	b.ResetTimer()
	var n atomic.Uint64
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			if l.SeenAt("bench:0", now) {
				n.Add(1)
			}
			i++
		}
	})
	if n.Load() == 0 {
		b.Fatal("no matches")
	}
}

func BenchmarkAllowDuplicate(b *testing.B) {
	dir := b.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0), WithAck(AckBuffered))
	if err != nil {
		b.Fatal(err)
	}
	defer l.Close()
	if ok, err := l.AllowAt("hot", now.Add(time.Hour), now); err != nil || !ok {
		b.Fatal(ok, err)
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if ok, err := l.AllowAt("hot", now.Add(time.Hour), now); err != nil || ok {
			b.Fatal(ok, err)
		}
	}
}

func BenchmarkAllowUniqueBuffered(b *testing.B) {
	dir := b.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0), WithAck(AckBuffered))
	if err != nil {
		b.Fatal(err)
	}
	defer l.Close()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := fmt.Sprintf("unique:%d", i)
		if ok, err := l.AllowAt(key, now.Add(time.Hour), now); err != nil || !ok {
			b.Fatal(ok, err)
		}
	}
}

func BenchmarkAllowUniqueBufferedPreparedKeys(b *testing.B) {
	dir := b.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0), WithAck(AckBuffered))
	if err != nil {
		b.Fatal(err)
	}
	defer l.Close()
	keys := make([]string, b.N)
	for i := range keys {
		keys[i] = "unique:" + strconv.Itoa(i)
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if ok, err := l.AllowAt(keys[i], now.Add(time.Hour), now); err != nil || !ok {
			b.Fatal(ok, err)
		}
	}
}

func BenchmarkAllowUniqueWritten(b *testing.B) {
	dir := b.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0), WithAck(AckWritten))
	if err != nil {
		b.Fatal(err)
	}
	defer l.Close()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := fmt.Sprintf("unique:%d", i)
		if ok, err := l.AllowAt(key, now.Add(time.Hour), now); err != nil || !ok {
			b.Fatal(ok, err)
		}
	}
}

func BenchmarkAllowBatchDurable(b *testing.B) {
	dir := b.TempDir()
	now := time.Unix(1_800_000_000, 0)
	l, err := Open(dir, WithSweepInterval(0))
	if err != nil {
		b.Fatal(err)
	}
	defer l.Close()
	const batchSize = 32768
	items := make([]BatchItem, batchSize)
	b.ResetTimer()
	for n := 0; n < b.N; n += batchSize {
		size := batchSize
		if remain := b.N - n; remain < size {
			size = remain
		}
		for i := 0; i < size; i++ {
			items[i] = BatchItem{
				Key:       "batch:" + strconv.Itoa(n+i),
				ExpiresAt: now.Add(time.Hour),
			}
		}
		if _, err := l.AllowBatchAt(items[:size], now); err != nil {
			b.Fatal(err)
		}
	}
}
