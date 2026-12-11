package adsb

import (
	"bytes"
	"encoding/hex"
	"runtime"
	"testing"
)

var benchmarkLongFrame = func() []byte {
	frame, err := hex.DecodeString(cprEvenFrame)
	if err != nil {
		panic(err)
	}
	return frame
}()
var benchmarkShortBody = []byte{0x58 | 0x03, 0x40, 0x50, 0x60}

func BenchmarkCRC24Long(b *testing.B) {
	b.SetBytes(int64(len(benchmarkLongFrame)))
	b.ReportAllocs()
	for iteration := 0; iteration < b.N; iteration++ {
		runtime.KeepAlive(CRC24(benchmarkLongFrame))
	}
}

func BenchmarkDecodeFrameLong(b *testing.B) {
	b.SetBytes(int64(len(benchmarkLongFrame)))
	b.ReportAllocs()
	for iteration := 0; iteration < b.N; iteration++ {
		frame, err := DecodeFrame(benchmarkLongFrame)
		if err != nil || frame == nil {
			b.Fatalf("decode failed: %v", err)
		}
		runtime.KeepAlive(frame)
	}
}

func BenchmarkDecodeFrameShort(b *testing.B) {
	benchmarkShortFrame := MustEncodeFrame(11, benchmarkShortBody)
	b.SetBytes(int64(len(benchmarkShortFrame)))
	b.ReportAllocs()
	for iteration := 0; iteration < b.N; iteration++ {
		frame, err := DecodeFrame(benchmarkShortFrame)
		if err != nil || frame == nil {
			b.Fatalf("decode failed: %v", err)
		}
		runtime.KeepAlive(frame)
	}
}

func BenchmarkFrameDecodeReuseLong(b *testing.B) {
	frame := new(Frame)
	b.SetBytes(int64(len(benchmarkLongFrame)))
	b.ReportAllocs()
	for iteration := 0; iteration < b.N; iteration++ {
		if err := frame.Decode(benchmarkLongFrame); err != nil {
			b.Fatalf("decode failed: %v", err)
		}
		runtime.KeepAlive(frame)
	}
}

func BenchmarkStreamDecoderFeedBlock(b *testing.B) {
	const framesPerBlock = 1024
	block := bytes.Repeat(benchmarkLongFrame, framesPerBlock)
	decoder := NewStreamDecoder()
	b.SetBytes(int64(len(block)))
	b.ReportAllocs()
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		results := decoder.Feed(block)
		if len(results) != framesPerBlock {
			b.Fatalf("results = %d, want %d", len(results), framesPerBlock)
		}
		decoder.Reset()
		runtime.KeepAlive(results)
	}
}

func BenchmarkStreamDecoderFeedByte(b *testing.B) {
	decoder := NewStreamDecoder()
	b.SetBytes(int64(len(benchmarkLongFrame)))
	b.ReportAllocs()
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		for _, value := range benchmarkLongFrame {
			if result, ok := decoder.FeedByte(value); ok {
				runtime.KeepAlive(result)
			}
		}
		decoder.Reset()
	}
}

func BenchmarkStreamDecoderOneFramePerFeed(b *testing.B) {
	decoder := NewStreamDecoder()
	b.SetBytes(int64(len(benchmarkLongFrame)))
	b.ReportAllocs()
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		results := decoder.Feed(benchmarkLongFrame)
		if len(results) != 1 || results[0].Err != nil {
			b.Fatalf("unexpected result: %+v", results)
		}
		runtime.KeepAlive(results[0].Frame)
	}
}

func BenchmarkEncodeFrameLong(b *testing.B) {
	body := benchmarkLongFrame[:LongFrameBytes-CRCSize]
	b.SetBytes(int64(len(benchmarkLongFrame)))
	b.ReportAllocs()
	for iteration := 0; iteration < b.N; iteration++ {
		frame, err := EncodeFrame(17, body)
		if err != nil {
			b.Fatal(err)
		}
		runtime.KeepAlive(frame)
	}
}
