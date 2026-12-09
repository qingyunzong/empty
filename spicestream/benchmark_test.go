package spicestream_test

import (
	"runtime"
	"testing"
	"time"

	"prescreen.local/ps-cc6a3daa3c/spicestream"
)

func BenchmarkReaderMiniSmall(b *testing.B) {
	frame := encodeMiniFrame(b, spicestream.MessageFirstChannelSpecific, make([]byte, 32))
	reader := spicestream.NewMiniReader(&cyclicReader{frame: frame},
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient))

	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	start := time.Now()
	for i := 0; i < b.N; i++ {
		frame, err := reader.ReadFrame()
		if err != nil {
			b.Fatal(err)
		}
		runtime.KeepAlive(frame)
	}
	elapsed := time.Since(start)
	b.ReportMetric(float64(b.N)/elapsed.Seconds(), "frames/s")
}

func BenchmarkReaderFullSmall(b *testing.B) {
	frame, err := spicestream.EncodeFrame(spicestream.Frame{
		Header: spicestream.Header{
			Format: spicestream.FormatFull,
			Serial: 1,
			Type:   spicestream.MessageFirstChannelSpecific,
			Size:   32,
		},
		Body: make([]byte, 32),
	})
	if err != nil {
		b.Fatal(err)
	}
	reader := spicestream.NewFullReader(&cyclicReader{frame: frame},
		spicestream.WithChannel(spicestream.ChannelMain, spicestream.DirectionServerToClient))

	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	start := time.Now()
	for i := 0; i < b.N; i++ {
		frame, err := reader.ReadFrame()
		if err != nil {
			b.Fatal(err)
		}
		runtime.KeepAlive(frame)
	}
	elapsed := time.Since(start)
	b.ReportMetric(float64(b.N)/elapsed.Seconds(), "frames/s")
}

func BenchmarkEncodeMiniSmall(b *testing.B) {
	frame := spicestream.Frame{
		Header: spicestream.Header{
			Format: spicestream.FormatMini,
			Type:   spicestream.MessageFirstChannelSpecific,
			Size:   32,
		},
		Body: make([]byte, 32),
	}
	b.SetBytes(38)
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		encoded, err := spicestream.EncodeFrame(frame)
		if err != nil {
			b.Fatal(err)
		}
		runtime.KeepAlive(encoded)
	}
}
