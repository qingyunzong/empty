package hsrpv2

import (
	"testing"
)

// benchStream builds a stream of n copies of a mixed advertisement set and
// returns the stream and the number of frames it contains.
func benchStream(b *testing.B, n int) []byte {
	b.Helper()
	frames := []*Frame{helloFrame(), fullFrameV6(), resignFrame()}
	var stream []byte
	for _, f := range frames {
		var err error
		if stream, err = AppendStream(stream, f); err != nil {
			b.Fatalf("AppendStream: %v", err)
		}
	}
	one := stream
	for len(stream) < n*len(one) {
		stream = append(stream, one...)
	}
	return stream[:n*len(one)]
}

func BenchmarkDecodeStream(b *testing.B) {
	const framesPerIter = 1024
	stream := benchStream(b, framesPerIter)
	d := NewDecoder()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	total := 0
	for i := 0; i < b.N; i++ {
		if _, err := d.Write(stream); err != nil {
			b.Fatalf("Write: %v", err)
		}
		for {
			f, err := d.Next()
			if err != nil {
				b.Fatalf("Next: %v", err)
			}
			if f == nil {
				break
			}
			total++
		}
	}
	b.ReportMetric(float64(total)/b.Elapsed().Seconds(), "frames/s")
}

func BenchmarkDecodeSingle(b *testing.B) {
	pkt, err := Marshal(fullFrameV6())
	if err != nil {
		b.Fatalf("Marshal: %v", err)
	}
	b.SetBytes(int64(len(pkt)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := Decode(pkt); err != nil {
			b.Fatalf("Decode: %v", err)
		}
	}
}

func BenchmarkMarshal(b *testing.B) {
	f := fullFrameV6()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := Marshal(f); err != nil {
			b.Fatalf("Marshal: %v", err)
		}
	}
}
