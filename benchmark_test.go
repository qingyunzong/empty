package delayidx

import (
	"fmt"
	"runtime"
	"testing"
	"time"
)

func BenchmarkScheduleCancelSingleCore(b *testing.B) {
	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	ix, err := Open(b.TempDir(),
		WithClock(fixedClock(testBase)),
		WithWALSize(64<<20, 1<<30),
		WithSyncMode(SyncOS),
	)
	if err != nil {
		b.Fatal(err)
	}
	defer ix.Close()
	due := testBase + int64(24*time.Hour)
	keys := make([]string, b.N)
	for i := range keys {
		keys[i] = fmt.Sprintf("bench-%08d", i)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		id := keys[i]
		if err := ix.ScheduleUnixNano(id, due, nil); err != nil {
			b.Fatal(err)
		}
		ok, err := ix.Cancel(id)
		if err != nil || !ok {
			b.Fatalf("cancel: %v %v", ok, err)
		}
	}
	elapsed := b.Elapsed().Seconds()
	if elapsed > 0 {
		b.ReportMetric(float64(b.N*2)/elapsed, "schedule+cancel/s")
	}
}

func BenchmarkScheduleCancelParallel(b *testing.B) {
	ix, err := Open(b.TempDir(),
		WithClock(fixedClock(testBase)),
		WithWALSize(64<<20, 1<<30),
		WithSyncMode(SyncOS),
	)
	if err != nil {
		b.Fatal(err)
	}
	defer ix.Close()
	due := testBase + int64(24*time.Hour)
	b.ReportAllocs()
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			id := fmt.Sprintf("p-%d-%d", i, time.Now().UnixNano())
			if err := ix.ScheduleUnixNano(id, due, nil); err != nil {
				b.Fatal(err)
			}
			ok, err := ix.Cancel(id)
			if err != nil || !ok {
				b.Fatalf("cancel: %v %v", ok, err)
			}
			i++
		}
	})
	elapsed := b.Elapsed().Seconds()
	if elapsed > 0 {
		b.ReportMetric(float64(b.N*2)/elapsed, "schedule+cancel/s")
	}
}
