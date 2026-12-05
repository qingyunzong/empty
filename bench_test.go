package hotkey

import (
	"testing"
	"time"
)

func BenchmarkCMSStandardUpdate(b *testing.B) {
	sk := NewCountMinSketch(4, 4096)
	keys := make([]string, 1024)
	for i := range keys {
		keys[i] = testKey(i)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		sk.Update(keys[i%len(keys)])
	}
}

func BenchmarkCMSConservativeUpdate(b *testing.B) {
	sk := NewConservativeCountMinSketch(4, 4096)
	keys := make([]string, 1024)
	for i := range keys {
		keys[i] = testKey(i)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		sk.Update(keys[i%len(keys)])
	}
}

func BenchmarkCMSQuery(b *testing.B) {
	sk := NewConservativeCountMinSketch(4, 4096)
	keys := make([]string, 1024)
	for i := range keys {
		keys[i] = testKey(i)
	}
	for i := 0; i < 100000; i++ {
		sk.Update(keys[i%len(keys)])
	}
	b.ReportAllocs()
	b.ResetTimer()
	var sink uint64
	for i := 0; i < b.N; i++ {
		sink += sk.Estimate(keys[i%len(keys)])
	}
	if sink == 0 {
		b.Fatal("sink")
	}
}

func BenchmarkSpaceSavingUpdate(b *testing.B) {
	ss := NewSpaceSaving(1024)
	keys := make([]string, 5000)
	for i := range keys {
		keys[i] = testKey(i)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		ss.Update(keys[i%len(keys)])
	}
}

func BenchmarkSlidingWindowObserve(b *testing.B) {
	w := NewSlidingWindow(WindowConfig{
		WindowDuration: 8 * time.Second,
		SubBuckets:     8,
		TopKCapacity:   256,
		CMSDepth:       4,
		CMSWidth:       1 << 14,
		Conservative:   true,
	})
	base := time.Now()
	keys := make([]string, 2000)
	for i := range keys {
		keys[i] = testKey(i)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		w.ObserveAt(keys[i%len(keys)], 1, base.Add(time.Duration(i%8)*time.Second))
	}
}
