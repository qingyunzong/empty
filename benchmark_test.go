package cyphal

import (
	"bytes"
	"testing"
)

func BenchmarkPushSingleFrame(b *testing.B) {
	e, _ := NewEncoder(8)
	frames, _ := e.Encode(0x123, 0, []byte("1234567"))
	r, _ := New()
	f := frames[0]
	sink := func(Transfer) error { return nil }
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := r.PushFunc(f, sink); err != nil {
			b.Fatal(err)
		}
	}
	b.ReportMetric(float64(b.N)/b.Elapsed().Seconds(), "frames/s")
}

func BenchmarkPushMultiFrame(b *testing.B) {
	e, _ := NewEncoder(8)
	payload := bytes.Repeat([]byte{0xA5}, 56)
	frames, _ := e.Encode(0x123, 0, payload)
	r, _ := New()
	sink := func(tr Transfer) error {
		if len(tr.Payload) != len(payload) {
			b.Fatal("corrupt transfer")
		}
		return nil
	}
	b.ReportAllocs()
	b.ResetTimer()
	frameCount := 0
	for i := 0; i < b.N; i++ {
		if err := r.PushFunc(frames[i%len(frames)], sink); err != nil {
			b.Fatal(err)
		}
		frameCount++
	}
	b.ReportMetric(float64(frameCount)/b.Elapsed().Seconds(), "frames/s")
}

func BenchmarkStreamFeed(b *testing.B) {
	e, _ := NewEncoder(8)
	frames, _ := e.Encode(0x123, 0, []byte("0123456789abcdef"))
	var stream []byte
	for _, f := range frames {
		stream, _ = AppendFrame(stream, f)
	}
	d, _ := NewStreamDecoder(8)
	sink := func(Frame) error { return nil }
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := d.FeedFunc(stream, sink); err != nil {
			b.Fatal(err)
		}
	}
	b.ReportMetric(float64(b.N*len(frames))/b.Elapsed().Seconds(), "frames/s")
}
