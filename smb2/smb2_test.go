package smb2

import (
	"bytes"
	"encoding/binary"
	"errors"
	"testing"
)

func buildHeader(tb testing.TB, command uint16, next uint32, payload []byte) []byte {
	tb.Helper()
	frame := make([]byte, HeaderSize+len(payload))
	frame[0] = 0xfe
	frame[1] = 'S'
	frame[2] = 'M'
	frame[3] = 'B'
	binary.LittleEndian.PutUint16(frame[4:], 1)
	binary.LittleEndian.PutUint16(frame[6:], HeaderSize)
	binary.LittleEndian.PutUint16(frame[12:], command)
	binary.LittleEndian.PutUint16(frame[14:], 1)
	binary.LittleEndian.PutUint32(frame[20:], next)
	binary.LittleEndian.PutUint64(frame[24:], 7)
	copy(frame[HeaderSize:], payload)
	return frame
}

func TestSingleCompoundRoundTrip(t *testing.T) {
	frame := Frame{Commands: []Command{
		{
			Command:   CommandCreate,
			Direction: DirectionRequest,
			Credits:   3,
			MessageID: 11,
			CreateRequest: &CreateRequest{
				RequestedOplockLevel: 0xff,
				Name:                 []byte("hello.txt"),
				Contexts: []CreateContext{{
					Name: []byte("QAAQ"),
					Data: []byte("context-data"),
				}},
			},
		},
		{
			Command:   CommandSessionSetup,
			Direction: DirectionResponse,
			Status:    StatusMoreProcessing,
			MessageID: 12,
			SessionResponse: &SessionSetupResponse{
				SessionFlags: SessionFlagIsGuest,
				SecurityBlob: []byte("spnego"),
			},
		},
	}}

	encoded, err := MarshalFrame(frame, nil)
	if err != nil {
		t.Fatalf("MarshalFrame: %v", err)
	}
	if len(encoded) < 2*HeaderSize {
		t.Fatalf("encoded too short: %d", len(encoded))
	}
	firstNext := binary.LittleEndian.Uint32(encoded[20:])
	if firstNext%8 != 0 {
		t.Fatalf("NextCommand not aligned: %d", firstNext)
	}

	decoded, err := DecodeFrame(encoded)
	if err != nil {
		t.Fatalf("DecodeFrame: %v", err)
	}
	if len(decoded.Commands) != 2 {
		t.Fatalf("command count = %d", len(decoded.Commands))
	}
	if decoded.Commands[0].NextCommand != firstNext || decoded.Commands[1].NextCommand != 0 {
		t.Fatalf("unexpected NextCommand values")
	}
	if !bytes.Equal(decoded.Commands[0].CreateRequest.Name, []byte("hello.txt")) {
		t.Fatalf("name mismatch")
	}
	if decoded.Commands[1].SessionState() != SessionStateInProgress {
		t.Fatalf("state = %v", decoded.Commands[1].SessionState())
	}

	reencoded, err := MarshalFrame(decoded, nil)
	if err != nil {
		t.Fatalf("re-marshal: %v", err)
	}
	if !bytes.Equal(encoded, reencoded) {
		t.Fatalf("compound frame did not round-trip byte-for-byte")
	}
}

func TestNegotiateContextValidation(t *testing.T) {
	request := NegotiateRequest{
		ClientGUID: make([]byte, 16),
		Dialects:   []uint16{0x0300, 0x0311},
		Contexts: []NegotiateContext{{
			Type: NegotiateContextEncryption,
			Data: []byte{1, 0, 2, 0},
		}},
	}
	size, err := negotiateRequestSize(&request)
	if err != nil {
		t.Fatal(err)
	}
	payload := make([]byte, size)
	if err := marshalNegotiateRequest(&request, payload); err != nil {
		t.Fatal(err)
	}
	decoded, err := decodeNegotiateRequest(payload)
	if err != nil {
		t.Fatal(err)
	}
	if len(decoded.Contexts) != 1 || decoded.Contexts[0].Type != NegotiateContextEncryption {
		t.Fatalf("context mismatch")
	}

	bad := append([]byte(nil), payload...)
	binary.LittleEndian.PutUint16(bad[negotiateRequestFixed+4:], 99)
	_, err = decodeNegotiateRequest(bad)
	if !errors.Is(err, ErrMalformed) {
		t.Fatalf("expected malformed context, got %v", err)
	}
}

func TestRejectMalformedFrames(t *testing.T) {
	base := buildHeader(t, CommandRead, 64, []byte("payload"))
	full := append([]byte(nil), base...)
	full = append(full, make([]byte, HeaderSize)...)
	binary.LittleEndian.PutUint32(full[20:], uint32(len(base)))
	tests := []struct {
		name string
		data []byte
		err  error
	}{
		{"truncated", base[:HeaderSize-1], ErrTruncated},
		{"unaligned next", func() []byte { b := append([]byte(nil), full...); binary.LittleEndian.PutUint32(b[20:], 65); return b }(), ErrUnalignedLink},
		{"backward next", func() []byte { b := append([]byte(nil), full...); binary.LittleEndian.PutUint32(b[20:], 16); return b }(), ErrCircularLink},
		{"short aligned next", func() []byte { b := append([]byte(nil), full...); binary.LittleEndian.PutUint32(b[20:], 32); return b }(), ErrCircularLink},
		{"overflow next", func() []byte { b := append([]byte(nil), full...); binary.LittleEndian.PutUint32(b[20:], 128); return b }(), ErrTruncated},
		{"bad protocol", func() []byte { b := append([]byte(nil), base...); b[0] = 0; return b }(), ErrMalformed},
	}

	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			if _, err := DecodeFrame(test.data); !errors.Is(err, test.err) {
				t.Fatalf("expected %v, got %v", test.err, err)
			}
		})
	}
}

func TestCompressionTransformValidation(t *testing.T) {
	transform := CompressionTransform{
		OriginalCompressedSegmentSize: 5,
		CompressionAlgorithm:          CompressionNone,
		UncompressedPayload:           []byte("hello"),
	}
	encoded, err := MarshalCompressionTransform(transform, nil)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := DecodeCompressionTransform(encoded)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(decoded.UncompressedPayload, transform.UncompressedPayload) {
		t.Fatalf("payload mismatch")
	}

	bad := append([]byte(nil), encoded...)
	binary.LittleEndian.PutUint32(bad[4:], 6)
	if _, err := DecodeCompressionTransform(bad); !errors.Is(err, ErrInvalidCompression) {
		t.Fatalf("expected invalid compression, got %v", err)
	}
}

func TestChainedCompressionTransformRoundTrip(t *testing.T) {
	transform := CompressionTransform{
		OriginalCompressedSegmentSize: 10,
		Flags:                         CompressionFlagChained,
		ChainedEntries: []CompressionEntry{
			{OriginalSize: 5, CompressionAlgorithm: CompressionNone, UncompressedPayload: []byte("hello")},
			{OriginalSize: 5, CompressionAlgorithm: CompressionNone, UncompressedPayload: []byte("world")},
		},
	}
	encoded, err := MarshalCompressionTransform(transform, nil)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := DecodeCompressionTransform(encoded)
	if err != nil {
		t.Fatal(err)
	}
	if len(decoded.ChainedEntries) != 2 {
		t.Fatalf("entry count = %d", len(decoded.ChainedEntries))
	}
	if string(decoded.ChainedEntries[0].UncompressedPayload) != "hello" ||
		string(decoded.ChainedEntries[1].UncompressedPayload) != "world" {
		t.Fatalf("chained payload mismatch: %#v", decoded.ChainedEntries)
	}
}

func TestFuzzDecodeNoPanic(t *testing.T) {
	inputs := [][]byte{
		nil,
		make([]byte, HeaderSize),
		buildHeader(t, CommandNegotiate, 0, make([]byte, 200)),
		buildHeader(t, CommandCreate, 0, make([]byte, 200)),
		buildHeader(t, CommandSessionSetup, 0, make([]byte, 100)),
	}
	for _, input := range inputs {
		_, _ = DecodeFrame(input)
		_, _ = DecodeCompressionTransform(input)
	}
}
