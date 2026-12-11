package ccsds_test

import (
	"bytes"
	"errors"
	"io"
	"strings"
	"testing"

	"prescreen.local/ps-1e74f9fd1f/ccsds"
)

// cyclicReader replays one complete packet without returning EOF so the
// benchmark measures repeated Decoder.Next calls rather than reader setup.
type cyclicReader struct {
	data []byte
	pos  int
}

func (r *cyclicReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		r.pos = 0
	}
	n := copy(p, r.data[r.pos:])
	r.pos += n
	return n, nil
}

func BenchmarkDecoderSmallPacket(b *testing.B) {
	packet, err := ccsds.NewPacket(1, ccsds.FlagsUnsegmented, 1, bytes.Repeat([]byte{0x55}, 64))
	if err != nil {
		b.Fatal(err)
	}
	wire, err := packet.MarshalBinary()
	if err != nil {
		b.Fatal(err)
	}
	reader := &cyclicReader{data: wire}
	decoder := ccsds.NewDecoder(reader)

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		decoded, err := decoder.Next()
		if err != nil {
			b.Fatal(err)
		}
		if len(decoded.Data) != 64 {
			b.Fatalf("unexpected data length %d", len(decoded.Data))
		}
	}
}

func BenchmarkDecoderMixedBlockThroughput(b *testing.B) {
	packets := goldenPackets()
	var buffer bytes.Buffer
	encoder := ccsds.NewEncoder(&buffer)
	for _, packet := range packets {
		if err := encoder.Encode(packet); err != nil {
			b.Fatal(err)
		}
	}
	wire := buffer.Bytes()
	packetsPerBlock := len(packets)

	b.SetBytes(int64(len(wire)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		decoder := ccsds.NewDecoder(bytes.NewReader(wire))
		count := 0
		for {
			packet, err := decoder.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				b.Fatal(err)
			}
			_ = packet
			count++
		}
		if count != packetsPerBlock {
			b.Fatalf("decoded %d packets, want %d", count, packetsPerBlock)
		}
	}
	b.ReportMetric(float64(packetsPerBlock*b.N)/b.Elapsed().Seconds(), "packets_per_second")
}

func BenchmarkReassemblerThreeSegmentMessage(b *testing.B) {
	first := wirePacket(7, ccsds.FlagsFirst, 1000, false, strings.Repeat("a", 100))
	middle := wirePacket(7, ccsds.FlagsContinuation, 1001, false, strings.Repeat("b", 100))
	last := wirePacket(7, ccsds.FlagsLast, 1002, false, strings.Repeat("c", 100))

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		reassembler := ccsds.NewReassembler()
		if _, err := reassembler.Push(first); err != nil {
			b.Fatal(err)
		}
		if _, err := reassembler.Push(middle); err != nil {
			b.Fatal(err)
		}
		message, err := reassembler.Push(last)
		if err != nil {
			b.Fatal(err)
		}
		if message == nil || message.SegmentCount != 3 || len(message.Data) != 300 {
			b.Fatalf("bad reassembled message: %+v", message)
		}
	}
}
