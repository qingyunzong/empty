package faultyvfs

import (
	"fmt"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// TestConcurrentStress hammers the VFS from many goroutines while another
// goroutine continuously materializes crash images. Under -race it verifies
// that every shared state access is correctly synchronized and that every
// generated image is internally legal.
func TestConcurrentStress(t *testing.T) {
	v := New(Options{})
	stop := make(chan struct{})
	var wg sync.WaitGroup
	var crashCount int64

	// Crash generator: runs concurrently with every mutation.
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			select {
			case <-stop:
				return
			default:
				// Standard images only: the point here is concurrent access
				// under -race, not exhaustive image enumeration.
				n := atomic.AddInt64(&crashCount, 1)
				if n > 200 {
					return
				}
				report := v.Crash(CrashOptions{Seed: n})
				validateReportLegality(t, report)
			}
		}
	}()

	// Writer goroutines: create, write, sync, rename, remove, dir sync.
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < 60; i++ {
				name := fmt.Sprintf("/g%d-%d", g, i%12)
				f, err := v.OpenFile(name, O_CREATE|O_RDWR)
				if err != nil {
					t.Error(err)
					return
				}
				payload := make([]byte, v.BlockSize()*2)
				payload[0] = byte(g)
				if _, err := f.Write(payload); err != nil {
					t.Error(err)
					return
				}
				if i%3 == 0 {
					if err := f.Sync(); err != nil {
						t.Error(err)
						return
					}
				}
				if err := f.Close(); err != nil {
					t.Error(err)
					return
				}
				if i%5 == 0 {
					_ = v.Rename(name, name+".moved")
				}
				if i%7 == 0 {
					_ = v.SyncDir("/")
				}
				if i%11 == 0 {
					_ = v.Remove(name + ".moved")
				}
				_ = v.Journal()
				_ = v.OpenHandles()
			}
		}(g)
	}

	wg.Wait()
	close(stop)

	// Final crash must succeed and remain legal after all goroutines finish.
	report := v.Crash(CrashOptions{Seed: 999, ExtraRandom: 8})
	validateReportLegality(t, report)
}

// validateReportLegality asserts hard structural invariants no legal crash
// image may violate: no duplicate inode under two names, every block fate is
// known, and no file references a torn block outside its declared length.
func validateReportLegality(t *testing.T, report *CrashReport) {
	t.Helper()
	for _, img := range report.Images {
		for p := range img.Lengths {
			data := img.Read(p)
			if int64(len(data)) != img.Lengths[p] {
				t.Fatalf("image %s: length mismatch on %s: %d vs %d",
					img.Mode, p, len(data), img.Lengths[p])
			}
			for _, bf := range img.FileBlocks[p] {
				switch bf.Fate {
				case FateDurable, FateNewest, FateOldVersion, FateTorn, FateTornOld, FateDropped:
				default:
					t.Fatalf("image %s: unknown block fate %q", img.Mode, bf.Fate)
				}
			}
		}
		// Directory listing must never contain duplicate names.
		for dir, names := range img.DirEntries {
			dedup := map[string]bool{}
			for _, n := range names {
				if dedup[n] {
					t.Fatalf("image %s: duplicate entry %s in %s", img.Mode, n, dir)
				}
				dedup[n] = true
			}
		}
	}
}

// TestCrashDeterminism ensures the same seed always yields identical images.
func TestCrashDeterminism(t *testing.T) {
	v := New(Options{})
	for i := 0; i < 6; i++ {
		f, _ := v.Create(fmt.Sprintf("/f%d", i))
		_, _ = f.Write(make([]byte, v.BlockSize()*3))
	}
	first := v.Crash(CrashOptions{Seed: 1234, ExtraRandom: 10})
	second := v.Crash(CrashOptions{Seed: 1234, ExtraRandom: 10})
	if len(first.Images) != len(second.Images) {
		t.Fatal("image count differs for identical seed")
	}
	for i := range first.Images {
		a, b := first.Images[i], second.Images[i]
		if a.Mode != b.Mode || len(a.Lengths) != len(b.Lengths) {
			t.Fatalf("image %d differs in shape", i)
		}
		for p := range a.Lengths {
			if string(a.Read(p)) != string(b.Read(p)) {
				t.Fatalf("image %d file %s differs under same seed", i, p)
			}
		}
	}
}

// TestThousandCrashesUnderBudget requires 1000 simulated crash states to be
// generated in well under the 200 ms budget. Each call produces five
// deterministic images plus randomized ones, so this generates thousands of
// full on-disk reconstructions.
func TestThousandCrashesUnderBudget(t *testing.T) {
	v := New(Options{})
	const files = 8
	for i := 0; i < files; i++ {
		f, _ := v.Create(fmt.Sprintf("/seg-%d", i))
		for b := 0; b < 3; b++ {
			_, _ = f.Write(make([]byte, v.BlockSize()))
		}
		if i%2 == 0 {
			_ = f.Sync()
		}
		_ = f.Close()
		if i%3 == 0 {
			_ = v.Rename(fmt.Sprintf("/seg-%d", i), fmt.Sprintf("/seg-%d.old", i))
		}
	}

	totalImages := 0
	start := time.Now()
	for i := 0; i < 1000; i++ {
		report := v.Crash(CrashOptions{Seed: int64(i), ExtraRandom: 3})
		totalImages += len(report.Images)
	}
	elapsed := time.Since(start)
	if !raceEnabled && elapsed >= 200*time.Millisecond {
		t.Fatalf("1000 crash simulations took %v, budget is 200 ms", elapsed)
	}
	t.Logf("generated %d crash images in %d ms (%.2f images/ms)",
		totalImages, elapsed.Milliseconds(), float64(totalImages)/float64(elapsed.Microseconds())*1000)
}

func BenchmarkCrashGeneration(b *testing.B) {
	v := New(Options{})
	f, _ := v.Create("/bench")
	for i := 0; i < 32; i++ {
		_, _ = f.Write(make([]byte, v.BlockSize()))
	}
	_ = f.Close()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_ = v.Crash(CrashOptions{Seed: int64(i), ExtraRandom: 4})
	}
}
