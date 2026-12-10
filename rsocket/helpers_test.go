package rsocket

import (
	"math/rand"
	"testing"
)

func mustEncodeTCP(tb testing.TB, frame *Frame) []byte {
	tb.Helper()
	wire, err := frame.EncodeTCP()
	if err != nil {
		tb.Fatalf("EncodeTCP(%s): %v", frame.Type, err)
	}
	return wire
}

func sampleFrames() []*Frame {
	setup := SetupInfo{
		Major:             1,
		Minor:             0,
		KeepaliveInterval: 30_000,
		MaxLifetime:       90_000,
		MetadataMIMEType:  "application/x.rsocket-metadata.v0",
		DataMIMEType:      "application/json",
		Metadata:          []byte(`{"route":"mesh.proxy"}`),
		Data:              []byte(`{"hello":"setup"}`),
	}

	return []*Frame{
		NewSetupFrame(setup, FlagSetupLease),
		&Frame{
			StreamID:      0,
			Type:          TypeLease,
			Flags:         FlagMetadata,
			LeaseRequests: 100,
			LeaseTTL:      5_000,
			Metadata:      []byte("lease-metadata"),
		},
		NewKeepaliveFrame(12_345, []byte("keepalive-data"), true),
		NewRequestResponseFrame(1, []byte("rr-metadata"), []byte(`{"q":1}`), 0),
		{
			StreamID: 3,
			Type:     TypeRequestFNF,
			Flags:    FlagMetadata,
			Metadata: []byte("fnf-metadata"),
			Data:     []byte("fire-and-forget"),
		},
		NewRequestStreamFrame(5, MaxDemand, []byte("stream-metadata"), []byte("stream-request"), 0),
		{
			StreamID: 7,
			Type:     TypeRequestChannel,
			Flags:    FlagMetadata,
			RequestN: 16,
			Metadata: []byte("channel-metadata"),
			Data:     []byte("channel-request"),
		},
		NewRequestNFrame(5, 32),
		{StreamID: 5, Type: TypeCancel},
		NewPayloadFrame(5, FlagNext|FlagComplete, []byte("payload-metadata"), []byte("response-one")),
		NewPayloadFrame(5, FlagNext, nil, []byte("response-two")),
		NewErrorFrame(5, ErrorCodeApplicationError, []byte("stream boom")),
		NewErrorFrame(0, ErrorCodeRejectedSetup, []byte("setup rejected")),
		{
			StreamID: 0,
			Type:     TypeMetadataPush,
			Flags:    FlagMetadata,
			Metadata: []byte("async-metadata-push"),
		},
		{
			StreamID: 0,
			Type:     TypeResume,
			Resume: &ResumeInfo{
				Major:                        1,
				Minor:                        0,
				ResumeToken:                  []byte("resume-token"),
				FirstAvailableClientPosition: 99,
				LastReceivedServerPosition:   88,
			},
		},
		{StreamID: 0, Type: TypeResumeOK, Position: 42},
		{
			StreamID:     9,
			Type:         TypeExtension,
			Flags:        FlagMetadata,
			ExtendedType: 0x12345678,
			Metadata:     []byte("extension-metadata"),
			Data:         []byte("extension-data"),
		},
		{StreamID: 11, Type: FrameType(0x20), Data: []byte("opaque-future-type")},
	}
}

func sampleWire(tb testing.TB) []byte {
	tb.Helper()
	var wire []byte
	for _, frame := range sampleFrames() {
		wire = append(wire, mustEncodeTCP(tb, frame)...)
	}
	return wire
}

func byteChunks(wire []byte) [][]byte {
	chunks := make([][]byte, len(wire))
	for i := range wire {
		chunks[i] = wire[i : i+1]
	}
	return chunks
}

func fixedChunks(wire []byte, size int) [][]byte {
	var chunks [][]byte
	for pos := 0; pos < len(wire); pos += size {
		end := pos + size
		if end > len(wire) {
			end = len(wire)
		}
		chunks = append(chunks, wire[pos:end])
	}
	return chunks
}

func randomChunks(wire []byte, seed int64, maxChunk int) [][]byte {
	rng := rand.New(rand.NewSource(seed))
	var chunks [][]byte
	pos := 0
	for pos < len(wire) {
		size := 1 + rng.Intn(maxChunk)
		if pos+size > len(wire) {
			size = len(wire) - pos
		}
		chunks = append(chunks, wire[pos:pos+size])
		pos += size
	}
	return chunks
}

func chunkPlans(wire []byte) map[string][][]byte {
	plans := map[string][][]byte{
		"whole":       {wire},
		"byte":        byteChunks(wire),
		"fixed-1":     fixedChunks(wire, 1),
		"fixed-2":     fixedChunks(wire, 2),
		"fixed-3":     fixedChunks(wire, 3),
		"fixed-7":     fixedChunks(wire, 7),
		"fixed-13":    fixedChunks(wire, 13),
		"fixed-64":    fixedChunks(wire, 64),
		"random-1":    randomChunks(wire, 1, 1),
		"random-2":    randomChunks(wire, 2, 2),
		"random-9":    randomChunks(wire, 9, 17),
		"random-42":   randomChunks(wire, 42, 37),
		"random-2026": randomChunks(wire, 2026, 128),
	}
	return plans
}

func feedChunks(decoder *Decoder, chunks [][]byte) ([]*Frame, error) {
	var frames []*Frame
	for _, chunk := range chunks {
		decoded, err := decoder.Feed(chunk)
		frames = append(frames, decoded...)
		if err != nil {
			return frames, err
		}
	}
	if err := decoder.Finish(); err != nil {
		return frames, err
	}
	return frames, nil
}

func decodeWireWithChunks(tb testing.TB, wire []byte, chunks [][]byte, cfg Config) ([]*Frame, error) {
	tb.Helper()
	return feedChunks(NewDecoder(cfg), chunks)
}
