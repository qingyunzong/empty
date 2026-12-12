package msgpack

import (
	"errors"
	"testing"
)

func benchEvent() Value {
	return MapValue(
		KV(StringValue("id"), IntValue(991827)),
		KV(StringValue("type"), StringValue("telemetry")),
		KV(StringValue("seq"), UintValue(424242)),
		KV(StringValue("ok"), BoolValue(true)),
		KV(StringValue("payload"), BinaryValue([]byte{0, 1, 2, 3, 4, 5, 6, 7})),
	)
}

func BenchmarkDecodeEvents(b *testing.B) {
	frame, err := Marshal(benchEvent())
	if err != nil {
		b.Fatal(err)
	}
	const frames = 2048
	// 单窗口保持在 MaxBuffer 之内，模拟真实连接上边收边消费。
	window := MaxBuffer / len(frame)
	if window > frames {
		window = frames
	}
	wire := make([]byte, 0, len(frame)*window)
	for i := 0; i < window; i++ {
		wire = append(wire, frame...)
	}
	b.ReportAllocs()
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	for n := 0; n < b.N; n++ {
		events := 0
		for events < frames {
			sd := NewStreamDecoder()
			if err := sd.Feed(wire); err != nil {
				b.Fatal(err)
			}
			for {
				_, err := sd.Next()
				if errors.Is(err, ErrIncomplete) {
					break
				}
				if err != nil {
					b.Fatal(err)
				}
				events++
			}
			if sd.Cap() > MaxBuffer {
				b.Fatalf("working set %d exceeds limit", sd.Cap())
			}
		}
		if events != frames {
			b.Fatalf("events=%d", events)
		}
	}
}

func BenchmarkDecodeEventsBytewise(b *testing.B) {
	frame, err := Marshal(benchEvent())
	if err != nil {
		b.Fatal(err)
	}
	const frames = 512
	var wire []byte
	for i := 0; i < frames; i++ {
		wire = append(wire, frame...)
	}
	b.ReportAllocs()
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	for n := 0; n < b.N; n++ {
		sd := NewStreamDecoder()
		events := 0
		for _, by := range wire {
			if err := sd.Feed([]byte{by}); err != nil {
				b.Fatal(err)
			}
			for {
				_, err := sd.Next()
				if errors.Is(err, ErrIncomplete) {
					break
				}
				if err != nil {
					b.Fatal(err)
				}
				events++
			}
		}
		if events != frames {
			b.Fatalf("events=%d", events)
		}
	}
}

func BenchmarkRejectMalformed(b *testing.B) {
	corpus := malformedCorpus()
	b.ReportAllocs()
	b.ResetTimer()
	for n := 0; n < b.N; n++ {
		for _, raw := range corpus {
			if _, _, err := Decode(raw); err == nil {
				b.Fatal("malformed input accepted")
			}
		}
	}
}
