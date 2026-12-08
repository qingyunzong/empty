package smb2

import (
	"bytes"
	"testing"
)

func makeBenchmarkCompoundFrame() Frame {
	payload1 := bytes.Repeat([]byte("a"), 512)
	payload2 := bytes.Repeat([]byte("b"), 512)
	return Frame{Commands: []Command{
		{Command: CommandRead, Direction: DirectionRequest, MessageID: 1, Payload: payload1},
		{Command: CommandWrite, Direction: DirectionRequest, MessageID: 2, Payload: payload2},
	}}
}

func BenchmarkCompoundRoundTrip(b *testing.B) {
	frame := makeBenchmarkCompoundFrame()
	encoded, err := MarshalFrame(frame, nil)
	if err != nil {
		b.Fatal(err)
	}
	encodeBuffer := make([]byte, 0, len(encoded))
	b.ReportAllocs()
	b.SetBytes(int64(len(encoded) * 2))
	b.ResetTimer()

	for iteration := 0; iteration < b.N; iteration++ {
		encodedFrame, marshalErr := MarshalFrame(frame, encodeBuffer[:0])
		if marshalErr != nil {
			b.Fatal(marshalErr)
		}
		decoded, decodeErr := DecodeFrame(encodedFrame)
		if decodeErr != nil {
			b.Fatal(decodeErr)
		}
		if len(decoded.Commands) != len(frame.Commands) {
			b.Fatal("compound command count mismatch")
		}
	}
}

func TestMillionCompoundAllocs(t *testing.T) {
	frame := makeBenchmarkCompoundFrame()
	encoded, err := MarshalFrame(frame, nil)
	if err != nil {
		t.Fatal(err)
	}
	encodeBuffer := make([]byte, 0, len(encoded))

	allocs := testing.AllocsPerRun(1_000_000, func() {
		encodedFrame, marshalErr := MarshalFrame(frame, encodeBuffer[:0])
		if marshalErr != nil {
			t.Fatal(marshalErr)
		}
		decoded, decodeErr := DecodeFrame(encodedFrame)
		if decodeErr != nil {
			t.Fatal(decodeErr)
		}
		if len(decoded.Commands) != len(frame.Commands) {
			t.Fatal("compound command count mismatch")
		}
	})
	if allocs > 2 {
		t.Fatalf("allocs per compound round-trip = %.2f, want <= 2", allocs)
	}
	t.Logf("allocs per million-iteration compound round-trip: %.2f", allocs)
}

func FuzzDecodeFrame(f *testing.F) {
	f.Add(buildHeader(f, CommandNegotiate, 0, make([]byte, 64)))
	f.Add(buildHeader(f, CommandCreate, 0, make([]byte, 128)))
	f.Add(buildHeader(f, CommandSessionSetup, 0, make([]byte, 64)))
	f.Fuzz(func(t *testing.T, data []byte) {
		frame, err := DecodeFrame(data)
		if err != nil {
			return
		}
		encoded, marshalErr := MarshalFrame(frame, make([]byte, 0, len(data)))
		if marshalErr != nil {
			t.Fatalf("valid frame failed to marshal: %v", marshalErr)
		}
		if len(encoded) > len(data) {
			t.Fatalf("re-encoded frame grew beyond original input")
		}
	})
}

func FuzzCompressionTransform(f *testing.F) {
	f.Add(make([]byte, 12))
	f.Add(append([]byte{0xfc, 'S', 'M', 'B', 5, 0, 0, 0, 0, 0, 0, 0}, []byte("hello")...))
	f.Fuzz(func(t *testing.T, data []byte) {
		transform, err := DecodeCompressionTransform(data)
		if err != nil {
			return
		}
		if _, err := MarshalCompressionTransform(transform, make([]byte, 0, len(data))); err != nil {
			t.Fatalf("valid transform failed to marshal: %v", err)
		}
	})
}

func FuzzNegotiateContexts(f *testing.F) {
	f.Add(make([]byte, 16))
	f.Fuzz(func(t *testing.T, data []byte) {
		_, _, _ = decodeNegotiateContextList(data, -1)
	})
}

func FuzzCreateContexts(f *testing.F) {
	f.Add(make([]byte, 16))
	f.Fuzz(func(t *testing.T, data []byte) {
		_, _, _ = decodeCreateContextList(data)
	})
}
