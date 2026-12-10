package rsocket

import (
	"fmt"
	"testing"
)

func benchmarkPackets(b *testing.B) [][]byte {
	b.Helper()
	frames := sampleFrames()
	packets := make([][]byte, 0, len(frames))
	for _, frame := range frames {
		packets = append(packets, mustEncodeTCP(b, frame))
	}
	return packets
}

func benchmarkMixedStream(b *testing.B, frameCount int) []byte {
	b.Helper()
	frames := sampleFrames()
	var stream []byte
	for i := 0; i < frameCount; i++ {
		stream = append(stream, mustEncodeTCP(b, frames[i%len(frames)])...)
	}
	return stream
}

func BenchmarkDecoderPerFrame(b *testing.B) {
	packets := benchmarkPackets(b)
	decoder := NewDecoder(DefaultConfig())
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		packet := packets[i%len(packets)]
		if _, err := decoder.Feed(packet); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkDecoderMixedStream(b *testing.B) {
	const frameCount = 4000
	stream := benchmarkMixedStream(b, frameCount)
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		decoder := NewDecoder(DefaultConfig())
		frames, err := decoder.Feed(stream)
		if err != nil {
			b.Fatal(err)
		}
		if len(frames) != frameCount {
			b.Fatalf("decoded %d frames, want %d", len(frames), frameCount)
		}
	}
	b.ReportMetric(float64(frameCount)*float64(b.N)/b.Elapsed().Seconds(), "frames/s")
}

func BenchmarkEncoderMixedFrames(b *testing.B) {
	frames := sampleFrames()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		for _, frame := range frames {
			if _, err := frame.EncodeTCP(); err != nil {
				b.Fatal(err)
			}
		}
	}
}

func BenchmarkReassemblerFragments(b *testing.B) {
	original := NewPayloadFrame(1, FlagNext|FlagComplete, []byte("metadata"),
		make([]byte, 4096))
	fragments, err := FragmentFrame(original, 128)
	if err != nil {
		b.Fatal(err)
	}
	decoded := make([]*Frame, len(fragments))
	for i, fragment := range fragments {
		wire := mustEncodeTCP(b, fragment)
		frame, err := DecodeFrame(wire[LengthPrefixSize:])
		if err != nil {
			b.Fatal(err)
		}
		decoded[i] = frame
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		reassembler := NewReassembler(DefaultReassemblyConfig())
		var result *Frame
		for _, frame := range decoded {
			message, err := reassembler.Push(frame)
			if err != nil {
				b.Fatal(err)
			}
			if message != nil {
				result = message
			}
		}
		if result == nil {
			b.Fatal("missing reassembled result")
		}
	}
}

func errCountMismatch(got, want int) error {
	return fmt.Errorf("decoded %d frames, want %d", got, want)
}

func errFragmentMismatch(group int) error {
	return fmt.Errorf("fragment group %d reassembly mismatch", group)
}
