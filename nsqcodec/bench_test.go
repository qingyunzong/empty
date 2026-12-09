package nsqcodec

import (
	"bytes"
	"errors"
	"io"
	"testing"
)

func buildPUBBenchData(msgSize, msgCount int) []byte {
	payload := deterministicBody(msgSize, 7)
	var data []byte
	data = AppendMagic(data)
	for i := 0; i < msgCount; i++ {
		data = append(data, EncodePUB("bench.topic", payload)...)
	}
	return data
}

func buildMPUBBenchData(cmdCount, msgPerCmd, msgSize int) []byte {
	payload := deterministicBody(msgSize, 11)
	messages := make([][]byte, msgPerCmd)
	for i := range messages {
		messages[i] = payload
	}
	mpub, err := EncodeMPUB("bench.mpub", messages)
	if err != nil {
		panic(err)
	}
	var data []byte
	data = AppendMagic(data)
	for i := 0; i < cmdCount; i++ {
		data = append(data, mpub...)
	}
	return data
}

// BenchmarkDecoderPUB_1KiB measures the pull Decoder on a stream of 1 KiB
// PUB messages (the audit-proxy hot path: framing + zero-copy body views).
func BenchmarkDecoderPUB_1KiB(b *testing.B) {
	const msgSize = 1 << 10
	const msgCount = 16 << 10 // ~16 MiB of payload per pass
	data := buildPUBBenchData(msgSize, msgCount)
	b.SetBytes(int64(len(data)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewDecoder(bytes.NewReader(data), Config{Mode: ModeClient})
		for {
			rec, err := d.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				b.Fatal(err)
			}
			if rec.Kind == KindMagic {
				continue
			}
			if rec == nil || len(rec.Body) != msgSize {
				b.Fatalf("bad PUB record: %+v", rec)
			}
		}
	}
}

// BenchmarkDecoderMPUB_Small measures full MPUB structural validation and
// iteration over many nested sub-messages.
func BenchmarkDecoderMPUB_Small(b *testing.B) {
	const cmdCount = 1024
	const msgPerCmd = 64
	const msgSize = 64
	data := buildMPUBBenchData(cmdCount, msgPerCmd, msgSize)
	b.SetBytes(int64(len(data)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewDecoder(bytes.NewReader(data), Config{Mode: ModeClient})
		for {
			rec, err := d.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				b.Fatal(err)
			}
			if rec.Kind == KindMagic {
				continue
			}
			if rec.MPUB == nil || rec.MPUB.Count != msgPerCmd {
				b.Fatalf("bad MPUB record: %+v", rec)
			}
			count := 0
			err = rec.MPUB.ForEach(func(_ int, msg []byte) error {
				count++
				if len(msg) != msgSize {
					b.Fatalf("sub-message size %d", len(msg))
				}
				return nil
			})
			if err != nil {
				b.Fatal(err)
			}
			if count != msgPerCmd {
				b.Fatalf("iterated %d messages, want %d", count, msgPerCmd)
			}
		}
	}
}

// BenchmarkStreamFeedChunks measures the push Stream driven with 4 KiB
// chunks, the integration shape used by a TCP audit pump.
func BenchmarkStreamFeedChunks(b *testing.B) {
	data := buildPUBBenchData(1<<10, 16<<10)
	cfg := Config{Mode: ModeClient}
	b.SetBytes(int64(len(data)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		s := NewStream(cfg)
		for off := 0; off < len(data); off += 4 << 10 {
			end := off + (4 << 10)
			if end > len(data) {
				end = len(data)
			}
			s.Feed(data[off:end])
			for {
				rec, err := s.Decode()
				if errors.Is(err, ErrNeedMore) {
					break
				}
				if err != nil {
					b.Fatal(err)
				}
				_ = rec
			}
		}
	}
}

// BenchmarkFrameDecoder measures server frame decoding including the
// fixed MESSAGE header unpacking.
func BenchmarkFrameDecoderMessage(b *testing.B) {
	var data []byte
	id := testMessageIDForBench("0123456789abcdef")
	body := deterministicBody(1<<10, 3)
	for i := 0; i < 16<<10; i++ {
		data = append(data, EncodeMessageFrame(1700000000000000000+int64(i), uint16(i%5), id, body)...)
	}
	b.SetBytes(int64(len(data)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewFrameDecoder(bytes.NewReader(data))
		for {
			rec, err := d.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				b.Fatal(err)
			}
			if rec.Kind == KindMagic {
				continue
			}
			if rec == nil || rec.FrameType != FrameMessage {
				b.Fatalf("bad frame: %+v", rec)
			}
		}
	}
}

func testMessageIDForBench(token string) MessageID {
	id, err := ParseMessageID(token)
	if err != nil {
		panic(err)
	}
	return id
}

// BenchmarkDecodeAll_PUB_1KiB measures the convenience batch API, which
// clones every record (safe retention) on top of the streaming core.
func BenchmarkDecodeAll_PUB_1KiB(b *testing.B) {
	const msgSize = 1 << 10
	const msgCount = 16 << 10
	data := buildPUBBenchData(msgSize, msgCount)
	cfg := Config{Mode: ModeClient}
	b.SetBytes(int64(len(data)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		records, err := DecodeAll(data, cfg)
		if err != nil {
			b.Fatal(err)
		}
		if len(records) != msgCount+1 {
			b.Fatalf("got %d records, want %d", len(records), msgCount+1)
		}
	}
}

// BenchmarkDecoderPUB_64B stresses many small payload records.
func BenchmarkDecoderPUB_64B(b *testing.B) {
	const msgSize = 64
	const msgCount = 64 << 10
	data := buildPUBBenchData(msgSize, msgCount)
	b.SetBytes(int64(len(data)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewDecoder(bytes.NewReader(data), Config{Mode: ModeClient})
		for {
			rec, err := d.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				b.Fatal(err)
			}
			_ = rec
		}
	}
}
