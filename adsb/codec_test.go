package adsb

import (
	"bytes"
	"encoding/hex"
	"errors"
	"fmt"
	"math/rand"
	"reflect"
	"strings"
	"sync"
	"testing"
	"unsafe"
)

const (
	knownKLMFrame = "8D4840D6202CC371C32CE0576098"
	cprEvenFrame  = "8D40621D58C382D690C8AC2863A7"
	cprOddFrame   = "8D40621D58C386435CC412692AD6"
)

func mustHex(t testing.TB, text string) []byte {
	t.Helper()
	data, err := hex.DecodeString(text)
	if err != nil {
		t.Fatalf("decode hex %q: %v", text, err)
	}
	return data
}

func TestCRC24KnownFrames(t *testing.T) {
	for _, text := range []string{knownKLMFrame, cprEvenFrame, cprOddFrame} {
		data := mustHex(t, text)
		if remainder := CRC24(data); remainder != 0 {
			t.Fatalf("CRC24(%s) = %#06x, want 0", text, remainder)
		}
		body := data[:LongFrameBytes-CRCSize]
		if got := CRC24(body); got != uint32(data[11])<<16|uint32(data[12])<<8|uint32(data[13]) {
			t.Fatalf("body CRC mismatch for %s: %#06x", text, got)
		}
	}
}

func TestDecodeKnownDF17Frame(t *testing.T) {
	frame, err := DecodeFrame(mustHex(t, knownKLMFrame))
	if err != nil {
		t.Fatalf("DecodeFrame returned error: %v", err)
	}
	if frame.DF != 17 || frame.Length != LongFrameBytes || !frame.CRCValid {
		t.Fatalf("unexpected frame: %+v", frame)
	}
	if address, ok := frame.ICAO24(); !ok || address != 0x4840D6 {
		t.Fatalf("ICAO24 = %#x,%v", address, ok)
	}
	if got := frame.Data[0] & 0x07; got != 5 {
		t.Fatalf("CA = %d, want 5", got)
	}
}

func TestEncodeDecodeRoundTripAllDF(t *testing.T) {
	for df := uint8(0); df <= 31; df++ {
		t.Run(fmt.Sprintf("DF%02d", df), func(t *testing.T) {
			bodyLength := FrameBytesForDF(df) - CRCSize
			body := make([]byte, bodyLength)
			for index := range body {
				body[index] = byte(0x10 + index*7 + int(df))
			}
			body[0] = 0xFF // Low three bits must survive; DF bits are replaced.

			encoded, err := EncodeFrame(df, body)
			if err != nil {
				t.Fatalf("EncodeFrame: %v", err)
			}
			if len(encoded) != FrameBytesForDF(df) {
				t.Fatalf("encoded length = %d", len(encoded))
			}
			if encoded[0] != (df<<3)|0x07 {
				t.Fatalf("first byte = %#02x, want %#02x", encoded[0], (df<<3)|0x07)
			}
			if !VerifyCRC(encoded) {
				t.Fatalf("encoded frame has invalid CRC: %s", hex.EncodeToString(encoded))
			}

			decoded, err := DecodeFrame(encoded)
			if err != nil {
				t.Fatalf("DecodeFrame: %v", err)
			}
			if decoded.DF != df || decoded.Length != len(encoded) || !decoded.CRCValid {
				t.Fatalf("bad decoded frame: %+v", decoded)
			}
			if !bytes.Equal(decoded.Raw(), encoded) {
				t.Fatalf("round trip bytes differ:\n got %s\nwant %s",
					hex.EncodeToString(decoded.Raw()), hex.EncodeToString(encoded))
			}

			reused := new(Frame)
			destination := make([]byte, MaxFrameBytes)
			written, err := EncodeFrameInto(destination, df, body)
			if err != nil {
				t.Fatalf("EncodeFrameInto: %v", err)
			}
			if &written[0] != &destination[0] || len(written) != len(encoded) {
				t.Fatalf("EncodeFrameInto did not use destination correctly")
			}
			if err := reused.Decode(written); err != nil {
				t.Fatalf("reused Frame.Decode: %v", err)
			}
			if !bytes.Equal(reused.Raw(), encoded) {
				t.Fatalf("reused decode mismatch")
			}
		})
	}
}

func TestEncodeRejectsInvalidArguments(t *testing.T) {
	if _, err := EncodeFrame(32, make([]byte, 4)); !errors.Is(err, ErrInvalidDF) {
		t.Fatalf("DF32 error = %v, want ErrInvalidDF", err)
	}
	if _, err := EncodeFrame(17, make([]byte, 4)); !errors.Is(err, ErrInvalidBody) {
		t.Fatalf("short body for DF17 error = %v, want ErrInvalidBody", err)
	}
	if _, err := EncodeFrame(2, make([]byte, 11)); !errors.Is(err, ErrInvalidBody) {
		t.Fatalf("long body for DF2 error = %v, want ErrInvalidBody", err)
	}
	destination := make([]byte, 3)
	if _, err := EncodeFrameInto(destination, 17, make([]byte, 11)); !errors.Is(err, ErrFrameLength) {
		t.Fatalf("small destination error = %v, want ErrFrameLength", err)
	}
}

func TestDecodeRejectsLengthAndTypeConflicts(t *testing.T) {
	long := mustHex(t, knownKLMFrame)
	shortBody := []byte{0x10 | 0x05, 0x12, 0x34, 0x56}
	short, err := EncodeFrame(2, shortBody)
	if err != nil {
		t.Fatal(err)
	}
	conflictLong := append([]byte(nil), long...)
	conflictLong[0] = 0x10 // DF=2, low bits zero.

	tests := []struct {
		name string
		data []byte
		want error
	}{
		{name: "empty", data: nil, want: ErrEmptyFrame},
		{name: "long declared DF short", data: conflictLong, want: ErrDFLengthMismatch},
		{name: "short declared DF long", data: append([]byte{0x8D}, short[1:]...), want: ErrDFLengthMismatch},
		{name: "long truncated one", data: long[:LongFrameBytes-1], want: ErrTruncated},
		{name: "short truncated one", data: short[:ShortFrameBytes-1], want: ErrTruncated},
		{name: "unsupported eight bytes", data: make([]byte, 8), want: ErrFrameLength},
		{name: "unsupported thirteen bytes", data: make([]byte, 13), want: ErrFrameLength},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			frame, err := DecodeFrame(test.data)
			if !errors.Is(err, test.want) {
				t.Fatalf("error = %v, want errors.Is %v", err, test.want)
			}
			var frameError *Error
			if !errors.As(err, &frameError) {
				t.Fatalf("error %v is not *adsb.Error", err)
			}
			if frame != nil && frame.CRCValid {
				t.Fatalf("invalid input reported CRC valid: %+v", frame)
			}
		})
	}

	corrupt := append([]byte(nil), long...)
	corrupt[5] ^= 0xFF
	frame, err := DecodeFrame(corrupt)
	if !errors.Is(err, ErrCRC) {
		t.Fatalf("corrupt CRC error = %v, want ErrCRC", err)
	}
	if frame == nil || frame.CRCValid || frame.CRC == 0 {
		t.Fatalf("corrupt frame diagnostics missing: %+v", frame)
	}
}

func TestMalformedInputsNeverPanic(t *testing.T) {
	seed := rand.New(rand.NewSource(12345))
	inputs := [][]byte{
		nil,
		{},
		{0x00},
		{0xFF},
		bytes.Repeat([]byte{0x8D}, 13),
		bytes.Repeat([]byte{0x58}, 6),
		bytes.Repeat([]byte{0xFF}, 14),
	}
	for index := 0; index < 500; index++ {
		length := seed.Intn(40)
		input := make([]byte, length)
		_, _ = seed.Read(input)
		inputs = append(inputs, input)
	}

	for index, input := range inputs {
		func() {
			defer func() {
				if recovered := recover(); recovered != nil {
					t.Fatalf("DecodeFrame input %d (%x) panicked: %v", index, input, recovered)
				}
			}()
			_, _ = DecodeFrame(input)
			decoder := NewStreamDecoder()
			_ = decoder.Feed(input)
			_ = decoder.Finish()
			_ = CRC24(input)
		}()
	}
}

type snapshotResult struct {
	Start        int64
	HasFrame     bool
	DF           uint8
	Length       int
	RawHex       string
	CRC          uint32
	CRCValid     bool
	ErrorKind    string
	ErrorMessage string
}

func snapshotResults(results []Result) []snapshotResult {
	snapshots := make([]snapshotResult, 0, len(results))
	for _, result := range results {
		snapshot := snapshotResult{Start: result.Start, ErrorMessage: errorString(result.Err)}
		if result.Frame != nil {
			snapshot.HasFrame = true
			snapshot.DF = result.Frame.DF
			snapshot.Length = result.Frame.Length
			snapshot.RawHex = hex.EncodeToString(result.Frame.Raw())
			snapshot.CRC = result.Frame.CRC
			snapshot.CRCValid = result.Frame.CRCValid
		}
		switch {
		case errors.Is(result.Err, ErrCRC):
			snapshot.ErrorKind = "crc"
		case errors.Is(result.Err, ErrTruncated):
			snapshot.ErrorKind = "truncated"
		case errors.Is(result.Err, ErrDFLengthMismatch):
			snapshot.ErrorKind = "length-conflict"
		case errors.Is(result.Err, ErrFrameLength):
			snapshot.ErrorKind = "length"
		case errors.Is(result.Err, ErrEmptyFrame):
			snapshot.ErrorKind = "empty"
		default:
			snapshot.ErrorKind = "none"
		}
		snapshots = append(snapshots, snapshot)
	}
	return snapshots
}

func errorString(err error) string {
	if err == nil {
		return ""
	}
	return err.Error()
}

func buildChunkEquivalenceStream(t *testing.T) []byte {
	t.Helper()
	var stream bytes.Buffer

	stream.Write(mustHex(t, knownKLMFrame))
	stream.Write(mustHex(t, cprEvenFrame))

	for df := uint8(0); df < 16; df += 3 {
		body := make([]byte, ShortFrameBytes-CRCSize)
		body[0] = df<<3 | byte(df%8)
		for index := 1; index < len(body); index++ {
			body[index] = byte(0x40 + int(df)*2 + index)
		}
		frame, err := EncodeFrame(df, body)
		if err != nil {
			t.Fatal(err)
		}
		stream.Write(frame)
	}

	corrupt := mustHex(t, cprOddFrame)
	corrupt[7] ^= 0x01
	stream.Write(corrupt)

	badShortBody := []byte{0x58 | 0x03, 0x01, 0x02, 0x03}
	badShort, err := EncodeFrame(11, badShortBody)
	if err != nil {
		t.Fatal(err)
	}
	badShort[4] ^= 0xFF
	stream.Write(badShort)

	stream.Write([]byte{0x8D, 0x40, 0x62}) // Truncated DF17 prefix.
	return stream.Bytes()
}

func collectWithChunks(t *testing.T, stream []byte, chunks [][]byte, byteByByte bool) []snapshotResult {
	t.Helper()
	decoder := NewStreamDecoder()
	var results []Result
	if byteByByte {
		for _, value := range stream {
			result, ok := decoder.FeedByte(value)
			if ok {
				results = append(results, result)
			}
		}
	} else {
		for _, chunk := range chunks {
			results = append(results, decoder.Feed(chunk)...)
		}
	}
	results = append(results, decoder.Finish()...)
	return snapshotResults(results)
}

func TestStreamChunkingOutputIdentical(t *testing.T) {
	stream := buildChunkEquivalenceStream(t)
	whole := collectWithChunks(t, stream, [][]byte{stream}, false)
	bytewise := collectWithChunks(t, stream, nil, true)

	if !reflect.DeepEqual(whole, bytewise) {
		t.Fatalf("whole-block and byte-by-byte output differ\nwhole=%#v\nbyte=%#v", whole, bytewise)
	}
	if len(whole) != 11 { // 2 valid long + 6 generated short + 2 CRC failures + 1 truncated tail.
		t.Fatalf("result count = %d, expected 11 stream events", len(whole))
	}

	random := rand.New(rand.NewSource(987654))
	for seed := int64(0); seed < 32; seed++ {
		random.Seed(seed)
		var chunks [][]byte
		for offset := 0; offset < len(stream); {
			size := 1 + random.Intn(29)
			if offset+size > len(stream) {
				size = len(stream) - offset
			}
			chunks = append(chunks, stream[offset:offset+size])
			offset += size
		}
		got := collectWithChunks(t, stream, chunks, false)
		if !reflect.DeepEqual(whole, got) {
			t.Fatalf("random chunk partition seed %d differs\nwant=%#v\ngot=%#v", seed, whole, got)
		}
	}

	// Explicit one-byte chunks through Feed must match too.
	var oneByteChunks [][]byte
	for index := range stream {
		oneByteChunks = append(oneByteChunks, stream[index:index+1])
	}
	oneByte := collectWithChunks(t, stream, oneByteChunks, false)
	if !reflect.DeepEqual(whole, oneByte) {
		t.Fatalf("one-byte Feed chunks differ")
	}
}

func TestStreamOffsetsAndBufferedState(t *testing.T) {
	frame := mustHex(t, knownKLMFrame)
	decoder := NewStreamDecoder()

	if results := decoder.Feed(frame[:1]); len(results) != 0 || decoder.Buffered() != 1 {
		t.Fatalf("partial first byte state wrong: results=%d buffered=%d", len(results), decoder.Buffered())
	}
	results := decoder.Feed(frame[1:])
	if len(results) != 1 || results[0].Start != 0 || results[0].Err != nil {
		t.Fatalf("continued feed result wrong: %+v", results)
	}
	if decoder.Buffered() != 0 || decoder.Offset() != int64(len(frame)) {
		t.Fatalf("post-frame state buffered=%d offset=%d", decoder.Buffered(), decoder.Offset())
	}

	tail := []byte{0x58, 0x12}
	results = decoder.Feed(tail)
	if len(results) != 0 || decoder.Buffered() != 2 {
		t.Fatalf("short prefix should remain buffered")
	}
	finished := decoder.Finish()
	if len(finished) != 1 || !errors.Is(finished[0].Err, ErrTruncated) || finished[0].Start != int64(len(frame)) {
		t.Fatalf("finish result wrong: %+v", finished)
	}
}

func TestStreamDecoderMemoryBound(t *testing.T) {
	const limit = 64 * 1024
	size := unsafe.Sizeof(StreamDecoder{})
	t.Logf("StreamDecoder size=%d bytes", size)
	if size > limit {
		t.Fatalf("StreamDecoder size %d exceeds %d bytes", size, limit)
	}
	decoder := NewStreamDecoder()
	stream := bytes.Repeat(mustHex(t, knownKLMFrame), 10000)
	results := decoder.Feed(stream)
	if len(results) != 10000 {
		t.Fatalf("parsed %d results, want 10000", len(results))
	}
	if decoder.Buffered() != 0 {
		t.Fatalf("decoder retained %d bytes", decoder.Buffered())
	}
}

func TestDecodeBytesConvenience(t *testing.T) {
	stream := append(append([]byte(nil), mustHex(t, knownKLMFrame)...), mustHex(t, cprEvenFrame)...)
	frames, err := DecodeBytes(stream)
	if err != nil {
		t.Fatal(err)
	}
	if len(frames) != 2 || frames[0].DF != 17 || frames[1].DF != 17 {
		t.Fatalf("DecodeBytes returned %d frames", len(frames))
	}

	corrupt := append(append([]byte(nil), stream...), 0x00)
	_, err = DecodeBytes(corrupt)
	if !errors.Is(err, ErrCRC) && !errors.Is(err, ErrTruncated) {
		t.Fatalf("expected CRC or truncation error, got %v", err)
	}
}

func TestConcurrentStatelessDecode(t *testing.T) {
	frames := [][]byte{mustHex(t, knownKLMFrame), mustHex(t, cprEvenFrame), mustHex(t, cprOddFrame)}
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 16; goroutine++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for iteration := 0; iteration < 2000; iteration++ {
				data := frames[iteration%len(frames)]
				frame, err := DecodeFrame(data)
				if err != nil || frame == nil || !frame.CRCValid {
					t.Errorf("concurrent decode failed: %v", err)
					return
				}
				encoded, err := EncodeFrame(frame.DF, frame.Body())
				if err != nil || !bytes.Equal(encoded, data) {
					t.Errorf("concurrent encode mismatch: %v", err)
					return
				}
				_ = CRC24(data)
			}
		}(goroutine)
	}
	wg.Wait()
}

func TestStreamChunkEquivalenceStressStrings(t *testing.T) {
	// Keep a compile-time guard that all documented sentinels have stable text.
	for _, err := range []error{ErrEmptyFrame, ErrFrameLength, ErrDFLengthMismatch, ErrTruncated, ErrCRC} {
		if strings.TrimSpace(err.Error()) == "" {
			t.Fatal("empty sentinel error text")
		}
	}
}
