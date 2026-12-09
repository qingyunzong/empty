package pcep_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"math/rand"
	"net"
	"strconv"
	"sync"
	"testing"

	"prescreen.local/ps-d9249f2dc1/pcep"
)

func mustFixture(t *testing.T, requestID uint32) []byte {
	t.Helper()
	data, err := pcep.ValidPathRequestFixture(requestID)
	if err != nil {
		t.Fatalf("build fixture: %v", err)
	}
	return data
}

func buildMessage(t *testing.T, messageType pcep.MessageType, body []byte) []byte {
	t.Helper()
	data := make([]byte, pcep.HeaderSize+len(body))
	data[0] = 0x20
	data[1] = byte(messageType)
	binary.BigEndian.PutUint16(data[2:4], uint16(len(data)))
	copy(data[pcep.HeaderSize:], body)
	return data
}

func objectBytes(class, objectType uint8, declaredLength uint16, payload []byte) []byte {
	out := make([]byte, declaredLength)
	out[0] = class
	out[1] = objectType << 4
	binary.BigEndian.PutUint16(out[2:4], declaredLength)
	copy(out[pcep.ObjectHeaderSize:], payload)
	return out
}

func errorCode(t *testing.T, err error) pcep.ErrorCode {
	t.Helper()
	var protocolErr *pcep.Error
	if !errors.As(err, &protocolErr) {
		t.Fatalf("expected *pcep.Error, got %T: %v", err, err)
	}
	return protocolErr.Code
}

func TestValidPCReqRoundTrip(t *testing.T) {
	fixture := mustFixture(t, 42)
	if got := binary.BigEndian.Uint16(fixture[2:4]); int(got) != len(fixture) {
		t.Fatalf("header length %d does not match frame %d", got, len(fixture))
	}
	if fixture[0] != 0x20 || fixture[1] != byte(pcep.MessagePCReq) {
		t.Fatalf("unexpected common header: % x", fixture[:4])
	}
	if fixture[4] != pcep.ClassRP || fixture[5] != 0x10 {
		t.Fatalf("RP object header mismatch: % x", fixture[4:8])
	}
	if length := binary.BigEndian.Uint16(fixture[6:8]); length != 12 {
		t.Fatalf("RP length = %d, want 12", length)
	}

	request, err := pcep.ParsePathRequest(fixture)
	if err != nil {
		t.Fatalf("ParsePathRequest: %v", err)
	}
	if request.RP.RequestID != 42 {
		t.Fatalf("RP-ID = %d, want 42", request.RP.RequestID)
	}
	if request.Endpoints.Source.String() != "203.0.113.10" ||
		request.Endpoints.Destination.String() != "203.0.113.20" {
		t.Fatalf("endpoints = %s -> %s", request.Endpoints.Source, request.Endpoints.Destination)
	}
	if request.LSPA == nil {
		t.Fatal("missing LSPA")
	}
	if request.LSPA.SetupPriority != 7 || request.LSPA.HoldingPriority != 0 {
		t.Fatalf("priorities = %d/%d", request.LSPA.SetupPriority, request.LSPA.HoldingPriority)
	}
	if !request.LSPA.LocalProtection {
		t.Fatal("expected L flag in LSPA")
	}
	if request.ERO == nil || len(request.ERO.Subobjects) != 2 {
		t.Fatalf("ERO subobjects = %v", request.ERO)
	}
	first := request.ERO.Subobjects[0]
	second := request.ERO.Subobjects[1]
	if first.Loose || first.Type != pcep.RouteSubobjectIPv4Prefix ||
		first.PrefixLength != 32 || first.IPv4.String() != "192.0.2.1" {
		t.Fatalf("first ERO hop invalid: %+v", first)
	}
	if !second.Loose || second.Type != pcep.RouteSubobjectIPv4Prefix ||
		second.IPv4.String() != "198.51.100.2" {
		t.Fatalf("second ERO hop invalid: %+v", second)
	}

	reencoded, err := pcep.EncodePCReq(pcep.RequestConfig{
		RequestID:       42,
		Source:          net.ParseIP("203.0.113.10"),
		Destination:     net.ParseIP("203.0.113.20"),
		SetupPriority:   7,
		HoldingPriority: 0,
		IncludeLSPA:     true,
		LocalProtection: true,
		ERO:             request.ERO.Subobjects,
	})
	if err != nil {
		t.Fatalf("re-encode: %v", err)
	}
	if !bytes.Equal(reencoded, fixture) {
		t.Fatalf("round-trip bytes differ\nfirst:  % x\nsecond: % x", fixture, reencoded)
	}
}

func TestCommonHeaderBoundaryErrors(t *testing.T) {
	tests := []struct {
		name string
		data []byte
		code pcep.ErrorCode
	}{
		{name: "nil", data: nil, code: pcep.CodeShortMessageHeader},
		{name: "three bytes", data: []byte{0x20, 0x03, 0x00}, code: pcep.CodeShortMessageHeader},
		{name: "bad version", data: []byte{0x00, 0x03, 0x00, 0x04}, code: pcep.CodeInvalidVersion},
		{name: "length below header", data: []byte{0x20, 0x03, 0x00, 0x03}, code: pcep.CodeMessageLengthTooSmall},
		{name: "declared length truncated", data: []byte{0x20, 0x03, 0x00, 0x64}, code: pcep.CodeTruncatedMessage},
		{name: "short object header", data: buildMessage(t, pcep.MessagePCReq, []byte{0x02}), code: pcep.CodeShortObjectHeader},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			_, err := pcep.Parse(test.data)
			if err == nil {
				t.Fatal("expected error")
			}
			if got := errorCode(t, err); got != test.code {
				t.Fatalf("code = %s, want %s (error: %v)", got, test.code, err)
			}
		})
	}
}

func TestObjectLengthBoundaryErrors(t *testing.T) {
	t.Run("object length below four", func(t *testing.T) {
		body := []byte{0x02, 0x10, 0x00, 0x03}
		data := buildMessage(t, pcep.MessagePCReq, body)
		_, err := pcep.Parse(data)
		if got := errorCode(t, err); got != pcep.CodeObjectLengthTooSmall {
			t.Fatalf("code = %s, want %s: %v", got, pcep.CodeObjectLengthTooSmall, err)
		}
	})

	t.Run("object length unaligned", func(t *testing.T) {
		data := buildMessage(t, pcep.MessagePCReq, objectBytes(pcep.ClassRP, 1, 5, []byte{0x00}))
		_, err := pcep.Parse(data)
		if got := errorCode(t, err); got != pcep.CodeObjectLengthAlignment {
			t.Fatalf("code = %s, want %s: %v", got, pcep.CodeObjectLengthAlignment, err)
		}
	})

	t.Run("object crosses message", func(t *testing.T) {
		body := []byte{0x02, 0x10, 0x00, 0x64}
		data := buildMessage(t, pcep.MessagePCReq, body)
		_, err := pcep.Parse(data)
		if got := errorCode(t, err); got != pcep.CodeObjectExceedsMessage {
			t.Fatalf("code = %s, want %s: %v", got, pcep.CodeObjectExceedsMessage, err)
		}
	})

	t.Run("trailing bytes rejected by Parse but consumed by Decode", func(t *testing.T) {
		fixture := mustFixture(t, 1)
		trailing := append(append([]byte{}, fixture...), 0x00)
		_, err := pcep.Parse(trailing)
		if got := errorCode(t, err); got != pcep.CodeTrailingBytes {
			t.Fatalf("code = %s, want %s: %v", got, pcep.CodeTrailingBytes, err)
		}
		message, consumed, err := pcep.DecodeMessage(trailing)
		if err != nil {
			t.Fatal(err)
		}
		if consumed != len(fixture) || message == nil {
			t.Fatalf("consumed=%d want %d message=%v", consumed, len(fixture), message)
		}
	})
}

func TestEROSubobjectStrictBoundaries(t *testing.T) {
	tests := []struct {
		name string
		body []byte
		code pcep.ErrorCode
	}{
		{
			name: "zero subobject length",
			body: []byte{0x07, 0x10, 0x00, 0x08, 0x01, 0x00, 0x00, 0x00},
			code: pcep.CodeSubobjectLengthTooSmall,
		},
		{
			name: "subobject crosses ERO and message",
			body: []byte{0x07, 0x10, 0x00, 0x0c, 0x01, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
			code: pcep.CodeSubobjectExceedsObject,
		},
		{
			name: "unaligned subobject stride",
			body: []byte{0x07, 0x10, 0x00, 0x0c, 0x01, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
			code: pcep.CodeSubobjectLengthAlignment,
		},
		{
			name: "ipv4 prefix too long",
			body: []byte{0x07, 0x10, 0x00, 0x0c, 0x01, 0x08, 0x21, 0x00, 10, 0, 0, 1},
			code: pcep.CodeInvalidSubobject,
		},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			data := buildMessage(t, pcep.MessagePCReq, test.body)
			_, err := pcep.Parse(data)
			if err == nil {
				t.Fatal("expected ERO validation error")
			}
			if got := errorCode(t, err); got != test.code {
				t.Fatalf("code = %s, want %s: %v", got, test.code, err)
			}
		})
	}
}

func TestRPLSPAAndEndpointSemantics(t *testing.T) {
	t.Run("RP id zero", func(t *testing.T) {
		rp := &pcep.RP{RequestID: 0}
		rpObject, err := rp.MarshalObject()
		if err != nil {
			t.Fatal(err)
		}
		ep := &pcep.Endpoints{Source: net.ParseIP("1.1.1.1"), Destination: net.ParseIP("2.2.2.2")}
		epObject, err := ep.MarshalObject()
		if err != nil {
			t.Fatal(err)
		}
		data, err := pcep.EncodeMessage(pcep.MessagePCReq, rpObject, epObject)
		if err != nil {
			t.Fatal(err)
		}
		_, err = pcep.ParsePathRequest(data)
		if got := errorCode(t, err); got != pcep.CodeInvalidRequestID {
			t.Fatalf("code = %s, want %s: %v", got, pcep.CodeInvalidRequestID, err)
		}
	})

	t.Run("LSPA priority out of range", func(t *testing.T) {
		lspaObject := objectBytes(pcep.ClassLSPA, 1, 20, []byte{
			0, 0, 0, 0, // ExcludeAny
			0, 0, 0, 0, // IncludeAny
			0, 0, 0, 0, // IncludeAll
			8, 0, 0, 0, // setup=8, holding=0, flags, reserved
		})
		data := buildMessage(t, pcep.MessagePCReq, lspaObject)
		_, err := pcep.Parse(data)
		if got := errorCode(t, err); got != pcep.CodeInvalidPriority {
			t.Fatalf("code = %s, want %s: %v", got, pcep.CodeInvalidPriority, err)
		}
	})

	t.Run("missing mandatory objects", func(t *testing.T) {
		data := mustFixture(t, 1)
		var withoutRP []byte
		// Remove the 12-byte RP object immediately after the common header and
		// rebuild the message length. The remaining chain starts with END-POINTS.
		withoutRP = append(append([]byte{}, data[:pcep.HeaderSize]...), data[16:]...)
		binary.BigEndian.PutUint16(withoutRP[2:4], uint16(len(withoutRP)))
		_, err := pcep.ParsePathRequest(withoutRP)
		if got := errorCode(t, err); got != pcep.CodeMissingRP {
			t.Fatalf("code = %s, want %s: %v", got, pcep.CodeMissingRP, err)
		}
	})
}

type chunkReader struct {
	data  []byte
	pos   int
	chunk int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	if r.chunk > 0 && n > r.chunk {
		n = r.chunk
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func TestReaderFragmentedInput(t *testing.T) {
	fixture := mustFixture(t, 7)
	for _, chunkSize := range []int{1, 2, 3, 7, 16, 64} {
		t.Run("chunk-"+strconv.Itoa(chunkSize), func(t *testing.T) {
			reader := pcep.NewReader(&chunkReader{data: fixture, chunk: chunkSize})
			message, err := reader.ReadMessage()
			if err != nil {
				t.Fatalf("ReadMessage chunk=%d: %v", chunkSize, err)
			}
			if !bytes.Equal(message.Raw, fixture) {
				t.Fatalf("decoded frame differs for chunk size %d", chunkSize)
			}
			if _, err := reader.ReadMessage(); !errors.Is(err, io.EOF) {
				t.Fatalf("second read error = %v, want io.EOF", err)
			}
		})
	}

	malformed := []byte{0x20, 0x03, 0x00, 0x0c, 0x07, 0x10, 0x00, 0x08, 0x01, 0xff, 0, 0}
	reader := pcep.NewReader(&chunkReader{data: malformed, chunk: 1})
	if _, err := reader.ReadMessage(); err == nil {
		t.Fatal("expected malformed fragmented ERO error")
	}
}

func TestStreamDecoderChunkFeedsAndFrames(t *testing.T) {
	fixture := mustFixture(t, 9)
	decoder := pcep.NewStreamDecoder()

	var messages []*pcep.Message
	for i := 0; i < len(fixture); i++ {
		decoded, err := decoder.Feed(fixture[i : i+1])
		if err != nil {
			t.Fatalf("byte feed %d: %v", i, err)
		}
		messages = append(messages, decoded...)
	}
	if len(messages) != 1 || !bytes.Equal(messages[0].Raw, fixture) {
		t.Fatalf("bytewise feed produced %d messages", len(messages))
	}

	twoFrames := append(append([]byte{}, fixture...), fixture...)
	decoder = pcep.NewStreamDecoder()
	rng := rand.New(rand.NewSource(5440))
	collected := 0
	for pos := 0; pos < len(twoFrames); {
		size := 1 + rng.Intn(13)
		if pos+size > len(twoFrames) {
			size = len(twoFrames) - pos
		}
		decoded, err := decoder.Feed(twoFrames[pos : pos+size])
		if err != nil {
			t.Fatalf("random feed at %d: %v", pos, err)
		}
		collected += len(decoded)
		pos += size
	}
	if collected != 2 {
		t.Fatalf("collected %d frames, want 2", collected)
	}

	decoder = pcep.NewStreamDecoder()
	frames, err := decoder.Feed(twoFrames)
	if err != nil || len(frames) != 2 {
		t.Fatalf("one Feed frames=%d err=%v", len(frames), err)
	}
	if _, err := decoder.Feed([]byte{0x20}); err != nil || decoder.PendingBytes() != 1 {
		t.Fatalf("partial feed err=%v pending=%d", err, decoder.PendingBytes())
	}
	if !bytes.Equal(frames[0].Raw, fixture) || !bytes.Equal(frames[1].Raw, fixture) {
		t.Fatal("returned frame bytes were mutated by later decoder activity")
	}
}

func TestConcurrentParseAndFeed(t *testing.T) {
	fixture := mustFixture(t, 123)
	malformed := [][]byte{
		nil,
		{0x20, 0x03},
		{0x20, 0x03, 0x00, 0x03},
		{0x20, 0x03, 0x00, 0xff},
		{0x20, 0x03, 0x00, 0x0c, 0x07, 0x10, 0x00, 0x08, 0x01, 0xff, 0, 0},
	}

	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 16; goroutine++ {
		wg.Add(1)
		go func(seed int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(seed + 1)))
			for iteration := 0; iteration < 400; iteration++ {
				data := fixture
				if iteration%2 == 0 {
					data = malformed[rng.Intn(len(malformed))]
				}
				message, err := pcep.Parse(data)
				if iteration%2 == 1 {
					if err != nil || message == nil {
						t.Errorf("valid fixture parse failed: %v", err)
						return
					}
				} else if err == nil && message == nil {
					t.Errorf("nil message without error")
					return
				}

				decoder := pcep.NewStreamDecoder()
				if _, err := decoder.Feed(data); err != nil && iteration%2 == 1 {
					t.Errorf("stream feed valid fixture: %v", err)
					return
				}

				reader := pcep.NewReader(bytes.NewReader(data))
				_, _ = reader.ReadMessage()
			}
		}(goroutine)
	}
	wg.Wait()
}

func FuzzParse(f *testing.F) {
	f.Add(benchmarkFixture)
	f.Add([]byte{0x20, 0x03, 0x00, 0x04})
	f.Add([]byte{0x20, 0x03, 0x00, 0x0c, 0x07, 0x10, 0x00, 0x08, 0x01, 0xff, 0, 0})
	f.Fuzz(func(t *testing.T, data []byte) {
		message, err := pcep.Parse(data)
		if err == nil && message == nil {
			t.Fatal("Parse returned nil message and nil error")
		}
		_, _, _ = pcep.DecodeMessage(data)
		decoder := pcep.NewStreamDecoder()
		_, _ = decoder.Feed(data)
		reader := pcep.NewReader(bytes.NewReader(data))
		_, _ = reader.ReadMessage()
		_ = pcep.Validate(data)
		if compact, err := pcep.ParsePathMessage(data); err == nil {
			_ = compact
		}
		var reused pcep.PathMessage
		_ = pcep.DecodePathMessage(&reused, data)
	})
}

func TestCompactPathMessageAndValidate(t *testing.T) {
	fixture := mustFixture(t, 42)
	if err := pcep.Validate(fixture); err != nil {
		t.Fatalf("Validate fixture: %v", err)
	}

	message, err := pcep.ParsePathMessage(fixture)
	if err != nil {
		t.Fatalf("ParsePathMessage: %v", err)
	}
	if message.ObjectCount != 4 {
		t.Fatalf("ObjectCount = %d, want 4", message.ObjectCount)
	}
	if message.RPRequestID != 42 || message.EndpointType != pcep.ObjectTypeEndPointsIPv4 {
		t.Fatalf("RP/endpoint = %d/%d", message.RPRequestID, message.EndpointType)
	}
	wantSource := net.ParseIP("203.0.113.10").To4()
	wantDestination := net.ParseIP("203.0.113.20").To4()
	if !bytes.Equal(message.SourceIPv4[:], wantSource) || !bytes.Equal(message.DestinationIPv4[:], wantDestination) {
		t.Fatalf("compact endpoints = % x -> % x", message.SourceIPv4, message.DestinationIPv4)
	}
	if !message.HasLSPA || message.SetupPriority != 7 || message.HoldingPriority != 0 || !message.LocalProtection {
		t.Fatalf("compact LSPA = %+v", message)
	}
	if !message.HasERO || len(message.Hops) != 2 {
		t.Fatalf("compact ERO hops = %+v", message.Hops)
	}
	if message.Hops[0].Type != 1 || message.Hops[0].IPv4 != [4]byte{192, 0, 2, 1} || message.Hops[0].Loose {
		t.Fatalf("first compact hop invalid: %+v", message.Hops[0])
	}
	if !message.Hops[1].Loose || message.Hops[1].IPv4 != [4]byte{198, 51, 100, 2} {
		t.Fatalf("second compact hop invalid: %+v", message.Hops[1])
	}

	var reused pcep.PathMessage
	for i := 0; i < 10; i++ {
		if err := pcep.DecodePathMessage(&reused, fixture); err != nil {
			t.Fatalf("reused decode %d: %v", i, err)
		}
		if len(reused.Hops) != 2 || reused.RPRequestID != 42 {
			t.Fatalf("reused message iteration %d invalid: %+v", i, reused)
		}
	}

	malformedERO := []byte{0x20, 0x03, 0x00, 0x0c, 0x07, 0x10, 0x00, 0x08, 0x01, 0xff, 0, 0}
	if err := pcep.Validate(malformedERO); err == nil {
		t.Fatal("Validate accepted malformed ERO")
	}
}

var benchmarkFixture = func() []byte {
	data, err := pcep.ValidPathRequestFixture(42)
	if err != nil {
		panic(err)
	}
	return data
}()
var benchmarkSink *pcep.Message
var compactSink pcep.PathMessage

func BenchmarkParse(b *testing.B) {
	b.SetBytes(int64(len(benchmarkFixture)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		message, err := pcep.Parse(benchmarkFixture)
		if err != nil {
			b.Fatal(err)
		}
		benchmarkSink = message
	}
}

func BenchmarkParsePathRequest(b *testing.B) {
	b.SetBytes(int64(len(benchmarkFixture)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		request, err := pcep.ParsePathRequest(benchmarkFixture)
		if err != nil {
			b.Fatal(err)
		}
		benchmarkSink = request.Message
	}
}

func BenchmarkValidate(b *testing.B) {
	b.SetBytes(int64(len(benchmarkFixture)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := pcep.Validate(benchmarkFixture); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkParsePathMessageCompact(b *testing.B) {
	b.SetBytes(int64(len(benchmarkFixture)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		message, err := pcep.ParsePathMessage(benchmarkFixture)
		if err != nil {
			b.Fatal(err)
		}
		compactSink = message
	}
}

func BenchmarkDecodePathMessageReused(b *testing.B) {
	var message pcep.PathMessage
	b.SetBytes(int64(len(benchmarkFixture)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := pcep.DecodePathMessage(&message, benchmarkFixture); err != nil {
			b.Fatal(err)
		}
		compactSink = message
	}
}
