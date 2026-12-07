package wtinylfu

import (
	"fmt"
	"math/rand"
	"testing"
)

func BenchmarkWTLFUSetGetZipf(b *testing.B) {
	c, err := New[int, int](Config[int, int]{
		MaxWeight: 1024,
		Hasher:    IntegerHasher[int](),
	})
	if err != nil {
		b.Fatal(err)
	}
	defer c.Close()

	rng := rand.New(rand.NewSource(7))
	zipf := rand.NewZipf(rng, 1.1, 1, 9_999)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := int(zipf.Uint64())
		if _, ok := c.Get(key); !ok {
			c.Set(key, i)
		}
	}
}

func BenchmarkSketchAddEstimate(b *testing.B) {
	s := newFrequencySketch(4096, 100_000)
	rng := rand.New(rand.NewSource(7))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		h := hashUint(rng.Uint64())
		s.add(h)
		_ = s.estimate(h)
	}
}

func BenchmarkParallelMixed(b *testing.B) {
	c, err := New[int, int](Config[int, int]{
		MaxWeight: 2048,
		Hasher:    IntegerHasher[int](),
	})
	if err != nil {
		b.Fatal(err)
	}
	defer c.Close()

	b.ReportAllocs()
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		rng := rand.New(rand.NewSource(13))
		for pb.Next() {
			key := rng.Intn(8000)
			if rng.Intn(2) == 0 {
				c.Set(key, key)
			} else {
				c.Get(key)
			}
		}
	})
}

func ExampleNew() {
	cache, err := New[string, string](Config[string, string]{
		MaxWeight:       1000,
		Hasher:          StringHasher[string](),
		JanitorInterval: 0, // manual Cleanup / AdaptHillClimber if desired
	})
	if err != nil {
		fmt.Println("error:", err)
		return
	}
	defer cache.Close()

	cache.Set("service/edge-1/route", "10.0.0.8:8443")
	if v, ok := cache.Get("service/edge-1/route"); ok {
		fmt.Println("resolved:", v)
	}
	fmt.Println("entries:", cache.Len())
	// Output:
	// resolved: 10.0.0.8:8443
	// entries: 1
}
