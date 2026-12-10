package afdx_test

import (
	"bytes"
	"encoding/binary"
	"runtime"
	"testing"

	"prescreen.local/ps-675d8b6a85/afdx"
)

const benchLoopFrames = 20000

func buildBenchStream(b *testing.B) ([]byte, int, int) {
	b.Helper()
	var stream bytes.Buffer
	payload := bytes.Repeat([]byte{0xa5}, 64)
	validFrames := 0
	malformedFrames := 0

	for i := 0; i < benchLoopFrames; i++ {
		if i%97 == 0 {
			malformedFrames++
			header := make([]byte, afdx.HeaderSize)
			copy(header, afdx.Magic[:])
			header[4] = afdx.ProtocolVersion
			binary.BigEndian.PutUint16(header[6:8], 1)
			header[8] = byte(i % 255)
			header[9] = byte(i % 2)
			// One byte above the default maximum payload.
			binary.BigEndian.PutUint16(header[10:12], afdx.DefaultMaxPayloadSize+1)
			stream.Write(header)
			continue
		}

		validFrames++
		sequence := byte(i%255) + 1
		frame := &afdx.Frame{
			VLID:     1,
			Sequence: sequence,
			Channel:  afdx.Channel(i % 2),
			Payload:  payload,
		}
		encoded, err := afdx.EncodeFrame(frame)
		if err != nil {
			b.Fatal(err)
		}
		stream.Write(encoded)
	}
	return stream.Bytes(), validFrames, malformedFrames
}

func BenchmarkStreamDecoder_MixedChunked4KiB(b *testing.B) {
	data, validFrames, malformedFrames := buildBenchStream(b)
	decoder, err := afdx.NewStreamDecoder()
	if err != nil {
		b.Fatal(err)
	}

	const chunkSize = 4096
	b.SetBytes(int64(len(data)))
	b.ReportMetric(float64(malformedFrames), "malformed_per_iter")
	b.ResetTimer()

	var recordCount int
	for iteration := 0; iteration < b.N; iteration++ {
		decoder.Reset()
		for pos := 0; pos < len(data); pos += chunkSize {
			end := pos + chunkSize
			if end > len(data) {
				end = len(data)
			}
			recordCount += len(decoder.Feed(data[pos:end]))
		}
		recordCount += len(decoder.Flush())
	}

	b.StopTimer()
	framesPerSecond := float64(b.N*validFrames) / b.Elapsed().Seconds()
	b.ReportMetric(framesPerSecond, "frames_per_sec")
	if recordCount == 0 {
		b.Fatal("decoder produced no records")
	}
	runtime.KeepAlive(decoder)
}

func BenchmarkStreamDecoder_WholeBlock(b *testing.B) {
	data, validFrames, _ := buildBenchStream(b)
	decoder, err := afdx.NewStreamDecoder()
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(data)))
	b.ResetTimer()

	var recordCount int
	for iteration := 0; iteration < b.N; iteration++ {
		decoder.Reset()
		recordCount += len(decoder.Feed(data))
		recordCount += len(decoder.Flush())
	}

	b.StopTimer()
	b.ReportMetric(float64(b.N*validFrames)/b.Elapsed().Seconds(), "frames_per_sec")
	if recordCount == 0 {
		b.Fatal("decoder produced no records")
	}
	runtime.KeepAlive(decoder)
}

func BenchmarkEncodeFrame(b *testing.B) {
	frame := &afdx.Frame{
		VLID:     0x1234,
		Sequence: 255,
		Channel:  afdx.ChannelA,
		Payload:  bytes.Repeat([]byte{0x5a}, 128),
	}
	b.SetBytes(int64(len(frame.Payload)))
	b.ReportAllocs()

	var sink []byte
	for i := 0; i < b.N; i++ {
		encoded, err := afdx.EncodeFrame(frame)
		if err != nil {
			b.Fatal(err)
		}
		sink = encoded
	}
	runtime.KeepAlive(sink)
}

func BenchmarkDecodeFrame(b *testing.B) {
	frame := &afdx.Frame{
		VLID:     0x1234,
		Sequence: 1,
		Channel:  afdx.ChannelB,
		Payload:  bytes.Repeat([]byte{0xa5}, 128),
	}
	encoded, err := afdx.EncodeFrame(frame)
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(encoded)))
	b.ReportAllocs()

	var sink *afdx.Frame
	for i := 0; i < b.N; i++ {
		decoded, _, err := afdx.DecodeFrame(encoded)
		if err != nil {
			b.Fatal(err)
		}
		sink = decoded
	}
	runtime.KeepAlive(sink)
}
