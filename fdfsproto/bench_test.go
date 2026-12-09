package fdfsproto

import (
	"fmt"
	"testing"
)

// benchStream builds ~4 MiB of mixed frames: many small metadata frames
// plus a few large file-content frames.
func benchStream(b *testing.B) []byte {
	b.Helper()
	var stream []byte
	var mb MetaDataBuilder
	for i := 0; i < 8; i++ {
		if err := mb.Add(fmt.Sprintf("key-%d", i), fmt.Sprintf("value-%d", i)); err != nil {
			b.Fatal(err)
		}
	}
	meta := mb.Bytes()
	big := make([]byte, 256<<10)
	for len(stream) < 4<<20 {
		var err error
		stream, err = AppendFrame(stream, CmdSetMetaData, 0, append(make([]byte, 0, 64+len(meta)), meta...))
		if err != nil {
			b.Fatal(err)
		}
		stream, err = AppendFrame(stream, CmdResp, 0, big)
		if err != nil {
			b.Fatal(err)
		}
	}
	return stream
}

// BenchmarkFeedWholeBuffer measures the zero-copy fast path: the entire
// stream is presented in one slice, as a gateway with a large read buffer
// would after a big read(2).
func BenchmarkFeedWholeBuffer(b *testing.B) {
	stream := benchStream(b)
	var bytesSeen int64
	d := NewDecoder(func(h Header, body []byte) error {
		bytesSeen += int64(len(body))
		return nil
	})
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := d.Feed(stream); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkFeed64KChunks measures the fragmented path with 64 KiB reads,
// the typical socket read size of a proxy.
func BenchmarkFeed64KChunks(b *testing.B) {
	stream := benchStream(b)
	d := NewDecoder(func(Header, []byte) error { return nil })
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		for off := 0; off < len(stream); off += 64 << 10 {
			end := off + 64<<10
			if end > len(stream) {
				end = len(stream)
			}
			if err := d.Feed(stream[off:end]); err != nil {
				b.Fatal(err)
			}
		}
	}
}

// BenchmarkFeedSmallFrames stresses per-frame overhead with tiny bodies.
func BenchmarkFeedSmallFrames(b *testing.B) {
	var stream []byte
	body := []byte("err: ok")
	for len(stream) < 1<<20 {
		var err error
		stream, err = AppendFrame(stream, CmdResp, 0, body)
		if err != nil {
			b.Fatal(err)
		}
	}
	d := NewDecoder(func(Header, []byte) error { return nil })
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := d.Feed(stream); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkParseMetaData(b *testing.B) {
	var mb MetaDataBuilder
	for i := 0; i < 64; i++ {
		if err := mb.Add(fmt.Sprintf("metadata-key-%d", i), fmt.Sprintf("metadata-value-%d", i)); err != nil {
			b.Fatal(err)
		}
	}
	data := mb.Bytes()
	b.SetBytes(int64(len(data)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := ParseMetaData(data, func(_, _ []byte) bool { return true }); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkAppendFrame(b *testing.B) {
	body := make([]byte, 64<<10)
	b.SetBytes(int64(HeaderSize + len(body)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := AppendFrame(make([]byte, 0, HeaderSize+len(body)), CmdResp, 0, body); err != nil {
			b.Fatal(err)
		}
	}
}
