package mbus

import (
	"bytes"
	"sync"
	"testing"
	"time"
)

func TestConcurrentDecodersRace(t *testing.T) {
	streams := [][]byte{buildMixedStream(t), {CharSingle, CharSingle}}
	var wg sync.WaitGroup
	for g := 0; g < 16; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			d, c := newCollectingDecoder(WithRecordParsing())
			data := streams[g%len(streams)]
			for round := 0; round < 200; round++ {
				c.events = nil
				d.Reset()
				for _, b := range data {
					if err := d.WriteByte(b); err != nil {
						t.Error(err)
						return
					}
				}
				if len(c.events) == 0 {
					t.Error("decoder produced no events")
					return
				}
			}
		}(g)
	}
	wg.Wait()
}

func TestConcurrentEncodersRace(t *testing.T) {
	payload := []byte{0x53, 0x01, 0x04, 0x06, 0x01, 0x02, 0x03, 0x04}
	var wg sync.WaitGroup
	for g := 0; g < 16; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			var buf bytes.Buffer
			enc := NewEncoder(&buf)
			for i := 0; i < 1000; i++ {
				if err := enc.WriteFrame(FrameLong, payload); err != nil {
					t.Error(err)
					return
				}
			}
		}()
	}
	wg.Wait()
}

var sinkFrames int64

func BenchmarkDecodeShortFrames(b *testing.B) {
	raw, _ := MarshalFrame(FrameShort, []byte{0x5B, 0x7A})
	var count int64
	d := NewDecoder(WithFrameHandler(func(*Frame) { count++ }))
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := d.Write(raw); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	sinkFrames = count
}

func BenchmarkDecodeLongFramesWithRecords(b *testing.B) {
	payload := []byte{0x53, 0x01, 0x04, 0x06, 0x01, 0x02, 0x03, 0x04, 0x0F, 0x00}
	raw, _ := MarshalFrame(FrameLong, payload)
	var count int64
	d := NewDecoder(WithRecordParsing(), WithFrameHandler(func(*Frame) { count++ }))
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := d.Write(raw); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	sinkFrames = count
}

func BenchmarkDecodeByteAtATime(b *testing.B) {
	raw, _ := MarshalFrame(FrameShort, []byte{0x5B, 0x7A})
	var count int64
	d := NewDecoder(WithFrameHandler(func(*Frame) { count++ }))
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		for _, v := range raw {
			if err := d.WriteByte(v); err != nil {
				b.Fatal(err)
			}
		}
	}
	b.StopTimer()
	sinkFrames = count
}

func TestDecoderZeroAllocs(t *testing.T) {
	raw, _ := MarshalFrame(FrameShort, []byte{0x5B, 0x7A})
	d := NewDecoder(WithFrameHandler(func(*Frame) {}))
	allocs := testing.AllocsPerRun(1000, func() {
		if _, err := d.Write(raw); err != nil {
			t.Fatal(err)
		}
	})
	if allocs != 0 {
		t.Fatalf("decoder hot path allocated %v times", allocs)
	}

	var buf bytes.Buffer
	enc := NewEncoder(&buf)
	payload := []byte{0x53, 0x01, 0x00}
	allocs = testing.AllocsPerRun(1000, func() {
		buf.Reset()
		if err := enc.WriteFrame(FrameLong, payload); err != nil {
			t.Fatal(err)
		}
	})
	if allocs != 0 {
		t.Fatalf("encoder hot path allocated %v times", allocs)
	}
}

func TestThroughput550kFramesPerSecond(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput test skipped in short mode")
	}
	raw, _ := MarshalFrame(FrameShort, []byte{0x5B, 0x7A})
	var count int64
	d := NewDecoder(WithFrameHandler(func(*Frame) { count++ }))

	// Warm up.
	for i := 0; i < 10000; i++ {
		_, _ = d.Write(raw)
	}

	const targetFrames = 2_000_000
	start := time.Now()
	for i := 0; i < targetFrames; i++ {
		_, _ = d.Write(raw)
	}
	elapsed := time.Since(start)
	if count < targetFrames {
		t.Fatalf("decoded %d of %d frames", count, targetFrames)
	}
	fps := float64(targetFrames) / elapsed.Seconds()
	t.Logf("throughput: %.0f frames/s (%s/frame)", fps, elapsed/targetFrames)
	if fps < 550_000 {
		t.Fatalf("throughput %.0f frames/s below 550000", fps)
	}
}
