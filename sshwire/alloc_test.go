package sshwire

import (
	"runtime"
	"testing"
)

// TestZeroAllocationReuse pins the hot streaming paths to zero allocations.
// A regression that reintroduces per-packet allocation fails this test.
func TestZeroAllocationReuse(t *testing.T) {
	stream := makePacketStream(32, 8192)

	t.Run("large writes", func(t *testing.T) {
		r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8), WithBufferSize(len(stream)+256))
		drain := func() {
			r.Reset()
			if _, err := r.Write(stream); err != nil {
				t.Fatal(err)
			}
			var pk Packet
			for r.Poll(&pk) == StatusOK {
			}
		}
		drain() // warm up
		allocs := testing.AllocsPerRun(5, drain)
		if allocs != 0 {
			t.Fatalf("large-write path allocated %v times/run", allocs)
		}
	})

	t.Run("fragmented writes", func(t *testing.T) {
		const chunk = 37
		r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8), WithBufferSize(len(stream)+chunk))
		drain := func() {
			r.Reset()
			for pos := 0; pos < len(stream); {
				end := pos + chunk
				if end > len(stream) {
					end = len(stream)
				}
				if _, err := r.Write(stream[pos:end]); err != nil {
					t.Fatal(err)
				}
				pos = end
				var pk Packet
				for r.Poll(&pk) == StatusOK {
				}
			}
		}
		drain()
		allocs := testing.AllocsPerRun(5, drain)
		if allocs != 0 {
			t.Fatalf("fragmented path allocated %v times/run", allocs)
		}
	})

	t.Run("reset reuses buffer", func(t *testing.T) {
		r, _ := NewReader(WithBinaryOnly(), WithBufferSize(4096))
		base := cap(r.buf)
		frag := make([]byte, 1024)
		drain := func() {
			r.Reset()
			_, _ = r.Write(frag)
			var pk Packet
			for r.Poll(&pk) == StatusOK {
			}
		}
		// Warm up enough to amortize one-time interface boxing on the cold
		// path; steady-state reuse must then be fully allocation-free.
		for i := 0; i < 50; i++ {
			drain()
		}
		var before, after runtime.MemStats
		runtime.ReadMemStats(&before)
		for i := 0; i < 100; i++ {
			drain()
		}
		runtime.ReadMemStats(&after)
		if after.Mallocs != before.Mallocs || cap(r.buf) != base {
			t.Fatalf("reset path allocated %d times, cap %d->%d",
				after.Mallocs-before.Mallocs, base, cap(r.buf))
		}
	})
}
