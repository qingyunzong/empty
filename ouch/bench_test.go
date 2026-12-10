package ouch

import (
	"testing"
	"time"
)

// nanotime 返回单调时钟纳秒，避免在测试中引入额外依赖。
func nanotime() int64 { return time.Now().UnixNano() }

// buildBenchmarkStream 构造包含下单、撤单、改单、成交回报的混合帧流。
func buildBenchmarkStream(tb testing.TB, frames int) []byte {
	tb.Helper()
	var stream []byte
	for i := 0; i < frames; i++ {
		var wire []byte
		var err error
		switch i % 4 {
		case 0:
			wire, err = MarshalMessage(PacketSequencedData, &EnterOrder{
				UserRefNum: uint32(i + 1), Side: 'B', Quantity: 100,
				Symbol: [8]byte{'G', 'O', 'O', 'G'}, Price: 250000, TimeInForce: '0',
				Display: 'Y', Capacity: 'A', ISOEligibility: 'N',
			})
		case 1:
			wire, err = MarshalMessage(PacketUnsequenced, &CancelOrder{UserRefNum: uint32(i + 1), Quantity: 0})
		case 2:
			wire, err = MarshalMessage(PacketSequencedData, &ReplaceOrder{
				ExistingUserRefNum: uint32(i), ReplacementUserRefNum: uint32(i + 1),
				Quantity: 80, Price: 240000, MinQuantity: 1,
			})
		case 3:
			wire, err = MarshalMessage(PacketSequencedData, &ModifyOrder{
				UserRefNum: uint32(i + 1), Side: 'S', Quantity: 50,
			})
		}
		if err != nil {
			tb.Fatalf("marshal: %v", err)
		}
		stream = append(stream, wire...)
	}
	return stream
}

// BenchmarkDecodeMixedStream 测量单会话混合报单流的解码吞吐（整段喂入，零拷贝快速路径）。
func BenchmarkDecodeMixedStream(b *testing.B) {
	const frames = 4096
	stream := buildBenchmarkStream(b, frames)
	d, err := NewDecoder(WithDirection(DirInbound))
	if err != nil {
		b.Fatal(err)
	}
	count := 0
	sink := func(e Event) {
		if e.Kind == KindMessage {
			count++
		}
	}
	b.ReportAllocs()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		count = 0
		d.Feed(stream, sink)
		if count != frames {
			b.Fatalf("decoded %d frames, want %d", count, frames)
		}
	}
}

// BenchmarkDecodeByteAtATime 测量最严苛逐字节喂入下的表现。
func BenchmarkDecodeByteAtATime(b *testing.B) {
	const frames = 512
	stream := buildBenchmarkStream(b, frames)
	sink := func(Event) {}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d, _ := NewDecoder(WithDirection(DirInbound))
		for j := range stream {
			d.Feed(stream[j:j+1], sink)
		}
	}
}

// TestThroughputFloor 在非 short 模式下断言单核解码稳定超过 25 万帧/秒。
func TestThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput floor skipped in short mode")
	}
	if raceEnabled {
		t.Skip("throughput floor skipped under race instrumentation")
	}
	const frames = 1 << 16
	stream := buildBenchmarkStream(t, frames)
	d, _ := NewDecoder(WithDirection(DirInbound))
	count := 0
	sink := func(e Event) {
		if e.Kind == KindMessage {
			count++
		}
	}
	// 预热。
	d.Feed(stream, sink)

	const iterations = 20
	var totalFrames int64
	start := nanotime()
	for i := 0; i < iterations; i++ {
		count = 0
		d.Feed(stream, sink)
		totalFrames += int64(count)
	}
	elapsed := nanotime() - start
	if count != frames {
		t.Fatalf("decoded %d frames, want %d", count, frames)
	}
	fps := float64(totalFrames) / (float64(elapsed) / 1e9)
	t.Logf("single-core throughput: %.0f frames/sec", fps)
	const required = 250000.0
	if fps < required {
		t.Fatalf("throughput %.0f fps below required %.0f", fps, required)
	}
}
