package bgp

import (
	"testing"
)

// mixedStream builds a reusable stream of OPEN, UPDATE, NOTIFICATION
// and KEEPALIVE messages of roughly n bytes.
func mixedStream(b *testing.B, n int) ([]byte, int) {
	b.Helper()
	unit := streamOf2(sampleOpen(), sampleUpdate(), Keepalive{},
		sampleUpdate(), Keepalive{}, Keepalive{})
	count := 0
	var out []byte
	for len(out) < n {
		out = append(out, unit...)
		count += 6
	}
	return out, count
}

func streamOf2(msgs ...Message) []byte {
	var out []byte
	for _, m := range msgs {
		b, err := Marshal(m)
		if err != nil {
			panic(err)
		}
		out = append(out, b...)
	}
	return out
}

// BenchmarkMixedStream measures single-core throughput on a continuous
// mixed-message stream delivered in 64 KiB reads. The acceptance target
// is 200k messages/second.
func BenchmarkMixedStream(b *testing.B) {
	stream, perStream := mixedStream(b, 1<<20)
	d := NewDecoder()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	total := 0
	for i := 0; i < b.N; i++ {
		for off := 0; off < len(stream); off += 64 << 10 {
			end := off + 64<<10
			if end > len(stream) {
				end = len(stream)
			}
			msgs, err := d.Feed(stream[off:end])
			if err != nil {
				b.Fatalf("Feed: %v", err)
			}
			total += len(msgs)
		}
	}
	b.ReportMetric(float64(total)/b.Elapsed().Seconds(), "msgs/s")
	if want := perStream * b.N; total != want {
		b.Fatalf("decoded %d messages, want %d", total, want)
	}
}

func BenchmarkKeepalive(b *testing.B) {
	wire := streamOf2(Keepalive{})
	stream := make([]byte, 0, len(wire)*10000)
	for len(stream) < 190000 {
		stream = append(stream, wire...)
	}
	d := NewDecoder()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	total := 0
	for i := 0; i < b.N; i++ {
		msgs, err := d.Feed(stream)
		if err != nil {
			b.Fatalf("Feed: %v", err)
		}
		total += len(msgs)
	}
	b.ReportMetric(float64(total)/b.Elapsed().Seconds(), "msgs/s")
}

func BenchmarkUpdate(b *testing.B) {
	wire := streamOf2(sampleUpdate())
	stream := make([]byte, 0, len(wire)*10000)
	for len(stream) < 1<<20 {
		stream = append(stream, wire...)
	}
	d := NewDecoder()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	total := 0
	for i := 0; i < b.N; i++ {
		msgs, err := d.Feed(stream)
		if err != nil {
			b.Fatalf("Feed: %v", err)
		}
		total += len(msgs)
	}
	b.ReportMetric(float64(total)/b.Elapsed().Seconds(), "msgs/s")
}
