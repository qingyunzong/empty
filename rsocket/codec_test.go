package rsocket

import (
	"bytes"
	"errors"
	"reflect"
	"testing"
)

func TestWireConstantsAndKnownLayout(t *testing.T) {
	if got := uint8(TypeRequestStream); got != 0x06 {
		t.Fatalf("REQUEST_STREAM type = 0x%02X, want 0x06", got)
	}
	if got := uint8(TypePayload); got != 0x0A {
		t.Fatalf("PAYLOAD type = 0x%02X, want 0x0A", got)
	}
	if got := uint8(TypeError); got != 0x0B {
		t.Fatalf("ERROR type = 0x%02X, want 0x0B", got)
	}

	requestStream := &Frame{StreamID: 10, Type: TypeRequestStream, RequestN: 10}
	got := mustEncodeTCP(t, requestStream)
	want := []byte{
		0x00, 0x00, 0x0A, // TCP length = 10 RSocket bytes
		0x00, 0x00, 0x00, 0x0A, // stream ID
		0x18, 0x00, // type 0x06 << 10, flags zero
		0x00, 0x00, 0x00, 0x0A, // initial request N
	}
	if !bytes.Equal(got, want) {
		t.Fatalf("REQUEST_STREAM wire bytes = %x, want %x", got, want)
	}

	payload := NewPayloadFrame(1, FlagNext|FlagComplete, nil, nil)
	raw, err := payload.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if raw[4] != 0x28 || raw[5] != 0x60 {
		t.Fatalf("PAYLOAD header word = %02X%02X, want 2860", raw[4], raw[5])
	}

	metadataFollow := &Frame{
		StreamID: 1,
		Type:     TypePayload,
		Flags:    FlagMetadata | FlagFollow,
		Metadata: []byte("m"),
		Data:     []byte("d"),
	}
	raw, err = metadataFollow.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if raw[4] != 0x29 || raw[5] != 0x80 {
		t.Fatalf("M|F header word = %02X%02X, want 2980", raw[4], raw[5])
	}
}

func TestFrameRoundTripAllRequiredTypes(t *testing.T) {
	for _, frame := range sampleFrames() {
		wire := mustEncodeTCP(t, frame)
		decoded, err := DecodeFrame(wire[LengthPrefixSize:])
		if err != nil {
			t.Fatalf("%s round-trip decode: %v", frame.Type, err)
		}
		rewired, err := decoded.EncodeTCP()
		if err != nil {
			t.Fatalf("%s re-encode: %v", frame.Type, err)
		}
		if !bytes.Equal(wire, rewired) {
			t.Fatalf("%s canonical round trip mismatch\nfirst: %x\nagain: %x",
				frame.Type, wire, rewired)
		}
	}

	setup := sampleFrames()[0]
	decodedSetup, err := DecodeFrame(mustEncodeTCP(t, setup)[LengthPrefixSize:])
	if err != nil {
		t.Fatal(err)
	}
	if decodedSetup.Setup == nil {
		t.Fatal("setup fields were not decoded")
	}
	if decodedSetup.Setup.Major != 1 || decodedSetup.Setup.Minor != 0 {
		t.Fatalf("setup version = %d.%d", decodedSetup.Setup.Major, decodedSetup.Setup.Minor)
	}
	if decodedSetup.Setup.KeepaliveInterval != 30_000 || decodedSetup.Setup.MaxLifetime != 90_000 {
		t.Fatalf("setup timings = %d/%d", decodedSetup.Setup.KeepaliveInterval, decodedSetup.Setup.MaxLifetime)
	}
	if string(decodedSetup.Setup.MetadataMIMEType) != "application/x.rsocket-metadata.v0" {
		t.Fatalf("metadata MIME = %q", decodedSetup.Setup.MetadataMIMEType)
	}
	if !bytes.Equal(decodedSetup.Setup.Metadata, []byte(`{"route":"mesh.proxy"}`)) {
		t.Fatalf("setup metadata = %q", decodedSetup.Setup.Metadata)
	}
	if !bytes.Equal(decodedSetup.Setup.Data, []byte(`{"hello":"setup"}`)) {
		t.Fatalf("setup data = %q", decodedSetup.Setup.Data)
	}
}

func TestChunkingProducesIdenticalFrames(t *testing.T) {
	wire := sampleWire(t)
	plans := chunkPlans(wire)

	reference, err := decodeWireWithChunks(t, wire, plans["whole"], DefaultConfig())
	if err != nil {
		t.Fatalf("whole decode: %v", err)
	}
	if len(reference) != len(sampleFrames()) {
		t.Fatalf("decoded %d frames, want %d", len(reference), len(sampleFrames()))
	}

	for name, chunks := range plans {
		frames, err := decodeWireWithChunks(t, wire, chunks, DefaultConfig())
		if err != nil {
			t.Fatalf("plan %s: %v", name, err)
		}
		if len(frames) != len(reference) {
			t.Fatalf("plan %s decoded %d frames, want %d", name, len(frames), len(reference))
		}
		if !reflect.DeepEqual(frames, reference) {
			t.Fatalf("plan %s frame sequence differs from whole-input sequence", name)
		}

		var reconstructed []byte
		for _, frame := range frames {
			reconstructed = append(reconstructed, mustEncodeTCP(t, frame)...)
		}
		if !bytes.Equal(reconstructed, wire) {
			t.Fatalf("plan %s re-encoded stream differs", name)
		}
	}
}

type malformedCase struct {
	name       string
	wire       []byte
	wantOffset int64
	want       error
}

func malformedCases() []malformedCase {
	return []malformedCase{
		{
			name:       "length-below-header",
			wire:       []byte{0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00},
			wantOffset: 0,
			want:       ErrInvalidFrameLength,
		},
		{
			name:       "zero-length",
			wire:       []byte{0x00, 0x00, 0x00},
			wantOffset: 0,
			want:       ErrInvalidFrameLength,
		},
		{
			name: "reserved-stream-id-bit",
			wire: append([]byte{0x00, 0x00, 0x06},
				0x80, 0x00, 0x00, 0x00, 0x28, 0x00),
			wantOffset: 0,
			want:       ErrReservedStreamID,
		},
		{
			name: "setup-nonzero-stream",
			wire: append([]byte{0x00, 0x00, 0x06},
				0x00, 0x00, 0x00, 0x01, 0x04, 0x00),
			wantOffset: 0,
			want:       ErrInvalidStreamID,
		},
		{
			name: "request-response-zero-stream",
			wire: append([]byte{0x00, 0x00, 0x06},
				0x00, 0x00, 0x00, 0x00, 0x10, 0x00),
			wantOffset: 0,
			want:       ErrInvalidStreamID,
		},
		{
			name: "keepalive-nonzero-stream",
			wire: append([]byte{0x00, 0x00, 0x06},
				0x00, 0x00, 0x00, 0x01, 0x0c, 0x00),
			wantOffset: 0,
			want:       ErrInvalidStreamID,
		},
		{
			name: "metadata-flag-without-length-field",
			wire: append([]byte{0x00, 0x00, 0x06},
				0x00, 0x00, 0x00, 0x01, 0x29, 0x00),
			wantOffset: 0,
			want:       ErrMetadataLength,
		},
		{
			name: "metadata-length-overflow",
			wire: []byte{
				0x00, 0x00, 0x0b, // frame length 11
				0x00, 0x00, 0x00, 0x01, 0x29, 0x00, // PAYLOAD + M
				0x00, 0x01, 0x00, // metadata length 256
				0x41, 0x42, // only two metadata/data bytes
			},
			wantOffset: 0,
			want:       ErrMetadataLength,
		},
		{
			name: "request-stream-zero-demand",
			wire: []byte{
				0x00, 0x00, 0x0a,
				0x00, 0x00, 0x00, 0x01, 0x18, 0x00,
				0x00, 0x00, 0x00, 0x00,
			},
			wantOffset: 0,
			want:       ErrInvalidDemand,
		},
		{
			name: "request-n-reserved-demand-bit",
			wire: []byte{
				0x00, 0x00, 0x0a,
				0x00, 0x00, 0x00, 0x01, 0x20, 0x00, // REQUEST_N 0x08 << 10
				0x80, 0x00, 0x00, 0x00,
			},
			wantOffset: 0,
			want:       ErrInvalidDemand,
		},
	}
}

func TestMalformedFramesRejectedWithStableOffsets(t *testing.T) {
	plans := []struct {
		name   string
		chunks func([]byte) [][]byte
	}{
		{"whole", func(w []byte) [][]byte { return [][]byte{w} }},
		{"byte", byteChunks},
		{"random-3", func(w []byte) [][]byte { return randomChunks(w, 3, 3) }},
		{"random-31", func(w []byte) [][]byte { return randomChunks(w, 31, 11) }},
	}

	for _, tc := range malformedCases() {
		t.Run(tc.name, func(t *testing.T) {
			var referenceOffset int64 = -1
			for _, plan := range plans {
				decoder := NewDecoder(DefaultConfig())
				var protocolErr *ProtocolError
				for _, chunk := range plan.chunks(tc.wire) {
					_, err := decoder.Feed(chunk)
					if err == nil {
						continue
					}
					if !errors.As(err, &protocolErr) {
						t.Fatalf("%s/%s: error type %T is not ProtocolError: %v", tc.name, plan.name, err, err)
					}
					if !errors.Is(err, tc.want) {
						t.Fatalf("%s/%s: error %v does not wrap %v", tc.name, plan.name, err, tc.want)
					}
					break
				}
				if protocolErr == nil {
					t.Fatalf("%s/%s: expected rejection", tc.name, plan.name)
				}
				if protocolErr.Offset != tc.wantOffset {
					t.Fatalf("%s/%s offset = %d, want %d", tc.name, plan.name, protocolErr.Offset, tc.wantOffset)
				}
				if referenceOffset == -1 {
					referenceOffset = protocolErr.Offset
				} else if protocolErr.Offset != referenceOffset {
					t.Fatalf("%s offset changed across chunking: %d vs %d", tc.name, referenceOffset, protocolErr.Offset)
				}
			}
		})
	}
}

func TestTruncatedStreamAndPartialFeeds(t *testing.T) {
	first := mustEncodeTCP(t, sampleFrames()[0])
	for cut := 1; cut < len(first); cut++ {
		decoder := NewDecoder(DefaultConfig())
		if _, err := decoder.Feed(first[:cut]); err != nil {
			t.Fatalf("cut %d unexpected feed error: %v", cut, err)
		}
		err := decoder.Finish()
		if !errors.Is(err, ErrTruncated) {
			t.Fatalf("cut %d Finish error = %v, want ErrTruncated", cut, err)
		}
	}

	wire := sampleWire(t)
	cuts := []int{1, 2, 3, 4, 5, 7, 13, 64, 127, len(wire) / 2, len(wire) - 1}
	for _, cut := range cuts {
		decoder := NewDecoder(DefaultConfig())
		firstFrames, err := decoder.Feed(wire[:cut])
		if err != nil {
			t.Fatalf("cut %d prefix feed: %v", cut, err)
		}
		restFrames, err := decoder.Feed(wire[cut:])
		if err != nil {
			t.Fatalf("cut %d remainder feed: %v", cut, err)
		}
		all := append(firstFrames, restFrames...)
		if err := decoder.Finish(); err != nil {
			t.Fatalf("cut %d finish: %v", cut, err)
		}
		if len(all) != len(sampleFrames()) {
			t.Fatalf("cut %d decoded %d frames, want %d", cut, len(all), len(sampleFrames()))
		}
	}
}
