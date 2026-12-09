package drda_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"math/rand"
	"net"
	"sync"
	"testing"

	"prescreen.local/ps-fb9725c594/drda"
)

func ddmObject(codePoint uint16, content []byte) []byte {
	object := make([]byte, drda.MinDDMObjectLength+len(content))
	binary.BigEndian.PutUint16(object[0:2], uint16(len(object)))
	binary.BigEndian.PutUint16(object[2:4], codePoint)
	copy(object[4:], content)
	return object
}

func dssFrame(format byte, correlation uint16, objects ...[]byte) []byte {
	payloadLen := 0
	for _, object := range objects {
		payloadLen += len(object)
	}
	frame := make([]byte, drda.HeaderSize+payloadLen)
	binary.BigEndian.PutUint16(frame[0:2], uint16(len(frame)))
	frame[2] = drda.Magic
	frame[3] = format
	binary.BigEndian.PutUint16(frame[4:6], correlation)
	offset := drda.HeaderSize
	for _, object := range objects {
		copy(frame[offset:], object)
		offset += len(object)
	}
	return frame
}

func validStream(t *testing.T) []byte {
	t.Helper()
	return buildValidStream()
}

func buildValidStream() []byte {
	first := dssFrame(
		drda.BuildFormat(drda.FlagChained|drda.FlagSameCorrelation, drda.DSSRequest),
		0x0001,
		ddmObject(0x1001, []byte("EXCSAT-attributes")),
	)
	middle := dssFrame(
		drda.BuildFormat(drda.FlagChained|drda.FlagContinue, drda.DSSRequest),
		0x0001,
		ddmObject(0x1002, []byte("chained-command-part")),
	)
	last := dssFrame(
		drda.BuildFormat(0, drda.DSSReply),
		0x0001,
		ddmObject(0x1219, []byte{0x00, 0x08}),
	)
	return bytes.Join([][]byte{first, middle, last}, nil)
}

type chunkReader struct {
	data []byte
	size int
	pos  int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	if r.size > 0 && n > r.size {
		n = r.size
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func feedStreamParser(t *testing.T, parser *drda.StreamParser, data []byte, rng *rand.Rand) []*drda.Frame {
	t.Helper()
	var frames []*drda.Frame
	for len(data) > 0 {
		chunkSize := 1
		if rng != nil {
			chunkSize = 1 + rng.Intn(11)
		}
		if chunkSize > len(data) {
			chunkSize = len(data)
		}
		chunk := data[:chunkSize]
		data = data[chunkSize:]
		got, err := parser.Feed(chunk)
		if err != nil {
			t.Fatalf("Feed(%d bytes) returned unexpected error: %v", chunkSize, err)
		}
		frames = append(frames, got...)
	}
	if err := parser.Finish(); err != nil {
		t.Fatalf("Finish returned unexpected error: %v", err)
	}
	return frames
}

func assertFramesEquivalent(t *testing.T, want []*drda.Frame, got []*drda.Frame, original []byte) {
	t.Helper()
	if len(got) != len(want) {
		t.Fatalf("frame count = %d, want %d", len(got), len(want))
	}
	for i := range want {
		if got[i].Length != want[i].Length || got[i].Format != want[i].Format ||
			got[i].CorrelationID != want[i].CorrelationID || got[i].Type != want[i].Type {
			t.Fatalf("frame %d header mismatch: got %+v want %+v", i, got[i], want[i])
		}
		if len(got[i].Objects) != len(want[i].Objects) {
			t.Fatalf("frame %d object count = %d, want %d", i, len(got[i].Objects), len(want[i].Objects))
		}
		for j := range want[i].Objects {
			if got[i].Objects[j].CodePoint != want[i].Objects[j].CodePoint ||
				!bytes.Equal(got[i].Objects[j].Raw, want[i].Objects[j].Raw) {
				t.Fatalf("frame %d object %d mismatch", i, j)
			}
		}
	}
	encoded, err := drda.EncodeFrames(got)
	if err != nil {
		t.Fatalf("EncodeFrames: %v", err)
	}
	if !bytes.Equal(encoded, original) {
		t.Fatalf("re-encoded stream differs byte-for-byte from original")
	}
}

func TestSingleFrameByteRoundTrip(t *testing.T) {
	original := dssFrame(0x02, 0x0000, ddmObject(0x1219, []byte{0x00, 0x08}))
	frames, err := drda.ParseStream(original)
	if err != nil {
		t.Fatalf("ParseStream: %v", err)
	}
	if len(frames) != 1 {
		t.Fatalf("frames = %d, want 1", len(frames))
	}
	frame := frames[0]
	if frame.Magic != drda.Magic || frame.Type != drda.DSSReply || frame.CorrelationID != 0 {
		t.Fatalf("unexpected header: magic=%02X type=%d rc=%04X", frame.Magic, frame.Type, frame.CorrelationID)
	}
	if len(frame.Objects) != 1 || frame.Objects[0].CodePoint != 0x1219 {
		t.Fatalf("unexpected objects: %+v", frame.Objects)
	}
	if !bytes.Equal(frame.Objects[0].Content, []byte{0x00, 0x08}) {
		t.Fatalf("object content = %X", frame.Objects[0].Content)
	}
	encoded, err := frame.MarshalBinary()
	if err != nil {
		t.Fatalf("MarshalBinary: %v", err)
	}
	if !bytes.Equal(encoded, original) {
		t.Fatalf("round trip mismatch:\n got %X\nwant %X", encoded, original)
	}
}

func TestAllTCPReadSplitSizesAreEquivalent(t *testing.T) {
	original := validStream(t)
	expected, err := drda.ParseStream(original)
	if err != nil {
		t.Fatalf("baseline ParseStream: %v", err)
	}

	for chunkSize := 1; chunkSize <= 32; chunkSize++ {
		decoder := drda.NewDecoder(&chunkReader{data: original, size: chunkSize})
		frames, err := drda.Decode(&chunkReader{data: original, size: chunkSize})
		if err != nil {
			t.Fatalf("Decode chunkSize=%d: %v", chunkSize, err)
		}
		assertFramesEquivalent(t, expected, frames, original)

		one, err := decoder.Next()
		if err != nil {
			t.Fatalf("Decoder.Next chunkSize=%d: %v", chunkSize, err)
		}
		if one.Index != 0 {
			t.Fatalf("first frame index = %d", one.Index)
		}
	}

	rng := rand.New(rand.NewSource(20261210))
	for iteration := 0; iteration < 200; iteration++ {
		parser := drda.NewStreamParser()
		frames := feedStreamParser(t, parser, original, rng)
		assertFramesEquivalent(t, expected, frames, original)
	}
}

func TestNetPipeArbitraryWrites(t *testing.T) {
	original := validStream(t)
	reader, writer := net.Pipe()
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		defer writer.Close()
		data := original
		rng := rand.New(rand.NewSource(42))
		for len(data) > 0 {
			n := 1 + rng.Intn(9)
			if n > len(data) {
				n = len(data)
			}
			if _, err := writer.Write(data[:n]); err != nil {
				return
			}
			data = data[n:]
		}
	}()
	frames, err := drda.Decode(reader)
	if err != nil {
		t.Fatalf("Decode pipe: %v", err)
	}
	assertFramesEquivalent(t, mustParse(t, original), frames, original)
	wg.Wait()
}

func TestChainRuleViolations(t *testing.T) {
	tests := []struct {
		name string
		data []byte
		code drda.Code
	}{
		{
			name: "continue without chained",
			data: dssFrame(0x21, 0x0001, ddmObject(0x1001, nil)),
			code: drda.CodeChainContinueWithoutChain,
		},
		{
			name: "same correlation without chained",
			data: dssFrame(0x11, 0x0001, ddmObject(0x1001, nil)),
			code: drda.CodeChainSameCorrelationWithoutChain,
		},
		{
			name: "continue at stream start",
			data: dssFrame(0x61, 0x0001, ddmObject(0x1001, nil)),
			code: drda.CodeContinuationNotFound,
		},
		{
			name: "chained at EOF",
			data: dssFrame(0x41, 0x0001, ddmObject(0x1001, nil)),
			code: drda.CodeChainingWithoutNextDSS,
		},
		{
			name: "same id hint mismatch",
			data: bytes.Join([][]byte{
				dssFrame(0x51, 0x0001, ddmObject(0x1001, nil)),
				dssFrame(0x01, 0x0002, ddmObject(0x1002, nil)),
			}, nil),
			code: drda.CodeCorrelationMismatchAfterHint,
		},
		{
			name: "continue after closed chain",
			data: bytes.Join([][]byte{
				dssFrame(0x01, 0x0001, ddmObject(0x1001, nil)),
				dssFrame(0x61, 0x0001, ddmObject(0x1002, nil)),
			}, nil),
			code: drda.CodeContinuationNotFound,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			_, err := drda.ParseStream(tc.data)
			var protocolErr *drda.ProtocolError
			if !errors.As(err, &protocolErr) {
				t.Fatalf("expected *ProtocolError, got %T: %v", err, err)
			}
			if protocolErr.Code != tc.code {
				t.Fatalf("code = %02X (%s), want %02X (%s); error: %v",
					int(protocolErr.Code), protocolErr.Code, int(tc.code), tc.code, err)
			}
		})
	}
}

func TestChainValidPatterns(t *testing.T) {
	patterns := [][]byte{
		bytes.Join([][]byte{
			dssFrame(0x51, 1, ddmObject(0x1001, []byte("a"))),
			dssFrame(0x01, 1, ddmObject(0x1002, []byte("b"))),
		}, nil),
		bytes.Join([][]byte{
			dssFrame(0x41, 7, ddmObject(0x1001, []byte("a"))),
			dssFrame(0x61, 7, ddmObject(0x1002, []byte("b"))),
			dssFrame(0x02, 7, ddmObject(0x1219, []byte{8})),
		}, nil),
		bytes.Join([][]byte{
			dssFrame(0x52, 9, ddmObject(0x1219, []byte{8})),
			dssFrame(0x62, 9, ddmObject(0x121A, []byte{4})),
			dssFrame(0x02, 9, ddmObject(0x121B, []byte{0})),
		}, nil),
	}
	for i, data := range patterns {
		if _, err := drda.ParseStream(data); err != nil {
			t.Fatalf("valid chain pattern %d rejected: %v", i, err)
		}
	}
}

func TestDDMLengthCannotCrossDSSBoundary(t *testing.T) {
	t.Run("short LL below four", func(t *testing.T) {
		data := dssFrame(0x02, 1, []byte{0x00, 0x03})
		_, err := drda.ParseStream(data)
		expectCode(t, err, drda.CodeObjectLengthLessThanFour)
	})

	t.Run("ordinary LL crosses outer boundary", func(t *testing.T) {
		data := dssFrame(0x02, 1, []byte{0x00, 0x10, 0x12, 0x19})
		_, err := drda.ParseStream(data)
		expectCode(t, err, drda.CodeObjectLengthMismatch)
	})

	t.Run("declared DSS truncated", func(t *testing.T) {
		data := []byte{0x00, 0x20, 0xD0, 0x02, 0x00, 0x01, 0x00, 0x04}
		_, err := drda.ParseStream(data)
		expectCode(t, err, drda.CodeDSSLengthMismatch)
	})

	t.Run("bad magic", func(t *testing.T) {
		data := dssFrame(0x02, 1, ddmObject(0x1219, nil))
		data[2] = 0x00
		_, err := drda.ParseStream(data)
		expectCode(t, err, drda.CodeBadMagic)
	})
}

func TestExtendedDDMLengthRoundTripAndBounds(t *testing.T) {
	content := bytes.Repeat([]byte("x"), 37)
	extended := make([]byte, drda.ExtendedDDMHeaderSize+len(content))
	binary.BigEndian.PutUint16(extended[0:2], drda.ExtendedLengthMarker)
	binary.BigEndian.PutUint32(extended[2:6], uint32(len(extended)))
	binary.BigEndian.PutUint16(extended[6:8], 0x220F)
	copy(extended[8:], content)

	data := dssFrame(0x03, 0x0001, extended)
	frames, err := drda.ParseStream(data)
	if err != nil {
		t.Fatalf("ParseStream extended: %v", err)
	}
	object := frames[0].Objects[0]
	if !object.Extended || object.CodePoint != 0x220F || object.Length != len(extended) {
		t.Fatalf("extended object decoded incorrectly: %+v", object)
	}
	if !bytes.Equal(object.Content, content) {
		t.Fatalf("extended content mismatch")
	}
	encoded, _ := frames[0].MarshalBinary()
	if !bytes.Equal(encoded, data) {
		t.Fatalf("extended round trip mismatch")
	}

	huge := []byte{0xFF, 0xFF, 0x00, 0x01, 0x00, 0x00, 0x10, 0x01}
	hugeData := dssFrame(0x03, 1, huge)
	_, err = drda.ParseStream(hugeData)
	expectCode(t, err, drda.CodeObjectLengthMismatch)

	truncated := []byte{0xFF, 0xFF, 0x00, 0x00}
	truncatedData := dssFrame(0x03, 1, truncated)
	_, err = drda.ParseStream(truncatedData)
	expectCode(t, err, drda.CodeWrongExtendedLength)
}

func TestDecoderRespectsFrameLimitBeforeAllocation(t *testing.T) {
	header := []byte{0xFF, 0xFF, 0xD0, 0x02, 0x00, 0x01}
	decoder := drda.NewDecoder(bytes.NewReader(header), drda.WithMaxFrameLength(128))
	_, err := decoder.Next()
	expectCode(t, err, drda.CodeDSSLengthMismatch)
}

func TestBadFrameStressNeverPanics(t *testing.T) {
	rng := rand.New(rand.NewSource(99173))
	seed := validStream(t)
	for iteration := 0; iteration < 3000; iteration++ {
		data := make([]byte, rng.Intn(180)+1)
		if iteration%3 == 0 && len(data) >= 6 {
			binary.BigEndian.PutUint16(data[0:2], uint16(1+rng.Intn(65535)))
			data[2] = drda.Magic
			data[3] = byte(rng.Intn(256))
			binary.BigEndian.PutUint16(data[4:6], uint16(rng.Intn(65536)))
		} else if iteration%3 == 1 {
			data = append(append([]byte(nil), seed...), data...)
		}

		_, _ = drda.ParseStream(data)

		decoder := drda.NewDecoder(bytes.NewReader(data))
		for {
			if _, err := decoder.Next(); err != nil {
				break
			}
		}

		parser := drda.NewStreamParser()
		for len(data) > 0 {
			n := 1 + rng.Intn(13)
			if n > len(data) {
				n = len(data)
			}
			_, _ = parser.Feed(data[:n])
			data = data[n:]
		}
		_ = parser.Finish()
	}
}

func TestConcurrentIndependentParsersUnderRace(t *testing.T) {
	valid := validStream(t)
	bad := []byte{0x00, 0x0A, 0xD0, 0x21, 0x00, 0x01, 0x00, 0x03, 0x12, 0x19}
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 16; goroutine++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(id + 1)))
			for iteration := 0; iteration < 250; iteration++ {
				frames, _ := drda.ParseStream(valid)
				_, _ = drda.EncodeFrames(frames)
				_, _ = drda.ParseStream(bad)

				decoder := drda.NewDecoder(bytes.NewReader(valid))
				for {
					if _, err := decoder.Next(); err != nil {
						break
					}
				}

				parser := drda.NewStreamParser()
				data := valid
				for len(data) > 0 {
					n := 1 + rng.Intn(17)
					if n > len(data) {
						n = len(data)
					}
					_, _ = parser.Feed(data[:n])
					data = data[n:]
				}
				_ = parser.Finish()
			}
		}(goroutine)
	}
	wg.Wait()
}

func FuzzParseNoPanic(f *testing.F) {
	f.Add([]byte(nil))
	f.Add([]byte{0x00, 0x06, 0xD0, 0x00, 0x00, 0x00})
	f.Add([]byte{0x00, 0x0A, 0xD0, 0x21, 0x00, 0x01, 0x00, 0x03, 0x12, 0x19})
	f.Add([]byte{0xFF, 0xFF, 0xD0, 0xFF, 0xFF, 0xFF})
	f.Add(buildValidStream())

	f.Fuzz(func(t *testing.T, data []byte) {
		_, _ = drda.ParseStream(data)

		decoder := drda.NewDecoder(bytes.NewReader(data))
		for {
			if _, err := decoder.Next(); err != nil {
				break
			}
		}

		parser := drda.NewStreamParser()
		_, _ = parser.Feed(data)
		_ = parser.Finish()
	})
}

func TestConvenienceCodecAPI(t *testing.T) {
	original := dssFrame(0x02, 0x0001, ddmObject(0x220F, []byte("query-reply")))
	frame, err := drda.ParseDSS(original)
	if err != nil {
		t.Fatalf("ParseDSS: %v", err)
	}

	var buffer bytes.Buffer
	encoder := drda.NewEncoder(&buffer)
	if err := encoder.Encode(frame); err != nil {
		t.Fatalf("Encoder.Encode: %v", err)
	}
	if !bytes.Equal(buffer.Bytes(), original) {
		t.Fatalf("Encoder output mismatch: %X", buffer.Bytes())
	}

	parser := drda.NewParser()
	frames, err := parser.Parse(original)
	if err != nil {
		t.Fatalf("Parser.Parse: %v", err)
	}
	if len(frames) != 1 {
		t.Fatalf("Parser.Parse frames = %d", len(frames))
	}
	if err := drda.VerifyDSS(original); err != nil {
		t.Fatalf("VerifyDSS: %v", err)
	}
	encoded, err := drda.EncodeDSS(frames[0])
	if err != nil || !bytes.Equal(encoded, original) {
		t.Fatalf("EncodeDSS mismatch: err=%v equal=%v", err, bytes.Equal(encoded, original))
	}

	reader := drda.NewReader(bytes.NewReader(original))
	decoded, err := reader.Next()
	if err != nil || decoded.CorrelationID != 1 {
		t.Fatalf("NewReader.Next: frame=%+v err=%v", decoded, err)
	}
}

func mustParse(t *testing.T, data []byte) []*drda.Frame {
	t.Helper()
	frames, err := drda.ParseStream(data)
	if err != nil {
		t.Fatalf("ParseStream: %v", err)
	}
	return frames
}

func expectCode(t *testing.T, err error, code drda.Code) {
	t.Helper()
	var protocolErr *drda.ProtocolError
	if !errors.As(err, &protocolErr) {
		t.Fatalf("expected *drda.ProtocolError code %02X, got %T: %v", int(code), err, err)
	}
	if protocolErr.Code != code {
		t.Fatalf("code = %02X, want %02X: %v", int(protocolErr.Code), int(code), err)
	}
}
