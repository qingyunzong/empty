package mpegts

import (
	"bytes"
	"errors"
	"io"
	"runtime"
	"testing"
	"time"
)

func buildMixedBenchmarkStream(tb testing.TB, packetCount int) []byte {
	tb.Helper()
	stream := make([]byte, 0, packetCount*PacketSize)
	continuity := make([]byte, 8)
	for i := 0; i < packetCount; i++ {
		pidIndex := i % len(continuity)
		pid := PID(0x0100 + pidIndex)
		cc := continuity[pidIndex]
		continuity[pidIndex] = (cc + 1) & 0x0f

		switch i % 3 {
		case 0:
			payload := testPayload(PacketSize-headerSize, byte(i))
			stream = append(stream, buildTestPacket(tb, pid, cc, AdaptationPayloadOnly, nil, payload)...)
		case 1:
			pcr := PCR{Base: uint64(i) * 300, Extension: uint16(i % 512), Reserved: 0x3f}
			adaptation := []byte{0x10}
			adaptation = pcr.appendTo(adaptation)
			payload := testPayload(PacketSize-5-len(adaptation), byte(i>>3))
			stream = append(stream, buildTestPacket(tb, pid, cc, AdaptationFieldAndPayload, adaptation, payload)...)
		default:
			adaptation := []byte{0x20, 0xff, 0xff, 0xff}
			payload := testPayload(PacketSize-5-len(adaptation), byte(i>>5))
			stream = append(stream, buildTestPacket(tb, pid, cc, AdaptationFieldAndPayload, adaptation, payload)...)
		}
	}
	return stream
}

func TestDecoderThroughput300kPacketsPerSecond(t *testing.T) {
	if raceEnabled {
		t.Skip("race-instrumented throughput is not the acceptance performance baseline")
	}
	const packetCount = 300_000
	stream := buildMixedBenchmarkStream(t, packetCount)

	previousGOMAXPROCS := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(previousGOMAXPROCS)

	decoder := NewDecoder(bytes.NewReader(stream), WithReadBufferSize(64<<10))
	start := time.Now()
	packets := 0
	for {
		event, err := decoder.NextEvent()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatalf("decoder error: %v", err)
		}
		if event.Type != EventPacket {
			t.Fatalf("unexpected rejection at %d: %+v", event.Offset, event.Rejection)
		}
		packets++
	}
	elapsed := time.Since(start)
	rate := float64(packets) / elapsed.Seconds()
	t.Logf("decoded %d mixed packets in %s: %.0f packets/s", packets, elapsed, rate)
	if packets != packetCount {
		t.Fatalf("decoded %d packets, want %d", packets, packetCount)
	}
	if rate < 300_000 {
		t.Fatalf("throughput %.0f packets/s is below 300000", rate)
	}
}

func BenchmarkDecoderMixedStream(b *testing.B) {
	const packetCount = 100_000
	stream := buildMixedBenchmarkStream(b, packetCount)
	b.SetBytes(int64(len(stream)))

	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		decoder := NewDecoder(bytes.NewReader(stream), WithReadBufferSize(64<<10))
		packets := 0
		for {
			event, err := decoder.NextEvent()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				b.Fatalf("decoder error: %v", err)
			}
			if event.Type == EventPacket {
				packets++
			}
		}
		if packets != packetCount {
			b.Fatalf("decoded %d packets, want %d", packets, packetCount)
		}
	}
	totalPackets := int64(b.N) * packetCount
	b.ReportMetric(float64(totalPackets)/b.Elapsed().Seconds(), "packets/s")
}

func BenchmarkDecodePacket(b *testing.B) {
	payload := testPayload(PacketSize-headerSize, 0x42)
	raw := buildTestPacket(b, PID(0x0100), 0x01, AdaptationPayloadOnly, nil, payload)
	b.SetBytes(PacketSize)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		packet, err := DecodePacket(raw)
		if err != nil || packet == nil {
			b.Fatalf("DecodePacket failed: %v", err)
		}
	}
}
