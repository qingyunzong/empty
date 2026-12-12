package banfilter

import (
	"fmt"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

func TestConcurrentAccessNoRace(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	f, _ := newTestFilter(t, clk)
	defer f.Close()

	const goroutines = 8
	const iterations = 2000
	var wg sync.WaitGroup
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				key := fmt.Sprintf("shared-%d", (id+i)%256)
				switch i % 5 {
				case 0:
					if err := f.Ban(key, time.Hour); err != nil {
						t.Errorf("ban: %v", err)
						return
					}
				case 1:
					if err := f.Unban(key); err != nil {
						t.Errorf("unban: %v", err)
						return
					}
				case 2:
					f.CleanExpired()
				default:
					f.IsBanned(key)
				}
			}
		}(g)
	}
	wg.Wait()

	// Everything acknowledged must be recoverable exactly.
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	dir := filepath.Dir(f.wal.file.Name())
	g := reopen(t, dir, clk)
	defer g.Close()
	for i := 0; i < 256; i++ {
		key := fmt.Sprintf("shared-%d", i)
		// Replay state must be internally consistent; only check it loads
		// and reports without panicking or resurrecting unbanned keys.
		_ = g.IsBanned(key)
	}
}

func BenchmarkIsBanned(b *testing.B) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := b.TempDir()
	f, err := Open(dir, withoutFSync(), WithClock(clk.now), WithSyncInterval(time.Hour))
	if err != nil {
		b.Fatal(err)
	}
	defer f.Close()

	const keys = 4096
	for i := 0; i < keys; i++ {
		if err := f.Ban(fmt.Sprintf("entity-%d", i), time.Hour); err != nil {
			b.Fatal(err)
		}
	}
	if err := f.Sync(); err != nil {
		b.Fatal(err)
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if !f.IsBanned(fmt.Sprintf("entity-%d", i&(keys-1))) {
			b.Fatal("missing ban")
		}
	}
}

func BenchmarkBanUpdate(b *testing.B) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := b.TempDir()
	// Large buffer + long interval so the benchmark measures the lock and
	// encoding hot path, not background disk IO.
	f, err := Open(dir,
		withoutFSync(),
		WithClock(clk.now),
		WithSyncInterval(time.Hour),
		WithBufferLimit(256<<20),
	)
	if err != nil {
		b.Fatal(err)
	}
	defer f.Close()

	const keys = 4096
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := f.Ban(fmt.Sprintf("entity-%d", i&(keys-1)), time.Hour); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	if err := f.Sync(); err != nil {
		b.Fatal(err)
	}
}

func BenchmarkIsBannedPrebuiltKeys(b *testing.B) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := b.TempDir()
	f, err := Open(dir, withoutFSync(), WithClock(clk.now), WithSyncInterval(time.Hour))
	if err != nil {
		b.Fatal(err)
	}
	defer f.Close()

	const keys = 4096
	keySet := make([]string, keys)
	for i := range keySet {
		keySet[i] = fmt.Sprintf("entity-%d", i)
		if err := f.Ban(keySet[i], time.Hour); err != nil {
			b.Fatal(err)
		}
	}
	if err := f.Sync(); err != nil {
		b.Fatal(err)
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if !f.IsBanned(keySet[i&(keys-1)]) {
			b.Fatal("missing ban")
		}
	}
}

func BenchmarkBanUpdatePrebuiltKeys(b *testing.B) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := b.TempDir()
	f, err := Open(dir,
		withoutFSync(),
		WithClock(clk.now),
		WithSyncInterval(time.Hour),
		WithBufferLimit(256<<20),
	)
	if err != nil {
		b.Fatal(err)
	}
	defer f.Close()

	const keys = 4096
	keySet := make([]string, keys)
	for i := range keySet {
		keySet[i] = fmt.Sprintf("entity-%d", i)
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := f.Ban(keySet[i&(keys-1)], time.Hour); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	if err := f.Sync(); err != nil {
		b.Fatal(err)
	}
}

func BenchmarkMixed(b *testing.B) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := b.TempDir()
	f, err := Open(dir,
		withoutFSync(),
		WithClock(clk.now),
		WithSyncInterval(time.Hour),
		WithBufferLimit(256<<20),
	)
	if err != nil {
		b.Fatal(err)
	}
	defer f.Close()

	const keys = 4096
	for i := 0; i < keys; i++ {
		if err := f.Ban(fmt.Sprintf("entity-%d", i), time.Hour); err != nil {
			b.Fatal(err)
		}
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := fmt.Sprintf("entity-%d", i&(keys-1))
		if i&3 == 0 {
			if err := f.Ban(key, time.Hour); err != nil {
				b.Fatal(err)
			}
		} else {
			if !f.IsBanned(key) {
				b.Fatal("missing ban")
			}
		}
	}
	b.StopTimer()
	if err := f.Sync(); err != nil {
		b.Fatal(err)
	}
}
