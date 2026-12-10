package framecodec

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math/rand"
	"testing"
)

func TestStreamFrameRelayBytewise(t *testing.T) {
	payload := bytes.Repeat([]byte{0x33}, 64)
	packet, err := EncodeFrameRelaySNAP(0x2A, [3]byte{0x00, 0x00, 0x00}, 0x0800, payload)
	if err != nil {
		t.Fatal(err)
	}
	want, err := DecodeFrameRelay(packet)
	if err != nil {
		t.Fatal(err)
	}

	stream := NewStreamDecoder()
	for i := range packet {
		if err := stream.Feed(packet[i : i+1]); err != nil {
			t.Fatalf("byte %d: %v", i, err)
		}
	}
	got, err := stream.FinishFrameRelay()
	if err != nil {
		t.Fatal(err)
	}
	assertSameFrameRelay(t, got, want)
}

func TestStreamAAL5Bytewise(t *testing.T) {
	payload := bytes.Repeat([]byte{0x44}, 120)
	packet, err := EncodeAAL5(payload)
	if err != nil {
		t.Fatal(err)
	}
	want, err := DecodeAAL5(packet)
	if err != nil {
		t.Fatal(err)
	}

	stream := NewStreamDecoder()
	for i := range packet {
		if err := stream.Feed(packet[i : i+1]); err != nil {
			t.Fatalf("byte %d: %v", i, err)
		}
	}
	got, err := stream.FinishAAL5()
	if err != nil {
		t.Fatal(err)
	}
	assertSameAAL5(t, got, want)
}

func TestStreamEveryTwoChunkSplit(t *testing.T) {
	frame, err := EncodeFrameRelaySNAP(9, [3]byte{0x00, 0x80, 0xC2}, 0x0001, bytes.Repeat([]byte{0x66}, 31))
	if err != nil {
		t.Fatal(err)
	}
	aal5, err := EncodeAAL5(bytes.Repeat([]byte{0x77}, 73))
	if err != nil {
		t.Fatal(err)
	}
	wantFrame, err := DecodeFrameRelay(frame)
	if err != nil {
		t.Fatal(err)
	}
	wantAAL5, err := DecodeAAL5(aal5)
	if err != nil {
		t.Fatal(err)
	}

	for cut := 0; cut <= len(frame); cut++ {
		stream := NewStreamDecoder()
		if err := stream.Feed(frame[:cut]); err != nil {
			t.Fatalf("frame cut %d prefix: %v", cut, err)
		}
		if err := stream.Feed(frame[cut:]); err != nil {
			t.Fatalf("frame cut %d suffix: %v", cut, err)
		}
		got, err := stream.FinishFrameRelay()
		if err != nil {
			t.Fatalf("frame cut %d: %v", cut, err)
		}
		assertSameFrameRelay(t, got, wantFrame)
	}

	for cut := 0; cut <= len(aal5); cut++ {
		stream := NewStreamDecoder()
		if err := stream.Feed(aal5[:cut]); err != nil {
			t.Fatalf("AAL5 cut %d prefix: %v", cut, err)
		}
		if err := stream.Feed(aal5[cut:]); err != nil {
			t.Fatalf("AAL5 cut %d suffix: %v", cut, err)
		}
		got, err := stream.FinishAAL5()
		if err != nil {
			t.Fatalf("AAL5 cut %d: %v", cut, err)
		}
		assertSameAAL5(t, got, wantAAL5)
	}
}

func TestStreamRandomChunks(t *testing.T) {
	frame, err := EncodeFrameRelay(0x3FF, 0xCC, bytes.Repeat([]byte{0x88}, 200))
	if err != nil {
		t.Fatal(err)
	}
	aal5, err := EncodeAAL5(bytes.Repeat([]byte{0x99}, 300))
	if err != nil {
		t.Fatal(err)
	}
	wantFrame, _ := DecodeFrameRelay(frame)
	wantAAL5, _ := DecodeAAL5(aal5)

	rng := rand.New(rand.NewSource(1))
	for iteration := 0; iteration < 200; iteration++ {
		decoded, err := feedRandomChunks(t, frame, rng).FinishFrameRelay()
		if err != nil {
			t.Fatal(err)
		}
		assertSameFrameRelay(t, decoded, wantFrame)

		decodedPDU, err := feedRandomChunks(t, aal5, rng).FinishAAL5()
		if err != nil {
			t.Fatal(err)
		}
		assertSameAAL5(t, decodedPDU, wantAAL5)
	}
}

func TestStreamCopiesInput(t *testing.T) {
	frame, err := EncodeFrameRelay(5, 0xCC, []byte{0xDE, 0xAD})
	if err != nil {
		t.Fatal(err)
	}
	chunk := append([]byte(nil), frame...)
	stream := NewStreamDecoder()
	if err := stream.Feed(chunk); err != nil {
		t.Fatal(err)
	}
	for i := range chunk {
		chunk[i] = 0xFF
	}
	decoded, err := stream.FinishFrameRelay()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(decoded.Payload, []byte{0xDE, 0xAD}) {
		t.Fatalf("payload=%x", decoded.Payload)
	}
}

func TestStreamFinishedPacketIsDetached(t *testing.T) {
	firstBytes, err := EncodeAAL5([]byte{0x01, 0x02, 0x03})
	if err != nil {
		t.Fatal(err)
	}
	secondBytes, err := EncodeAAL5(bytes.Repeat([]byte{0xFE}, 100))
	if err != nil {
		t.Fatal(err)
	}
	stream := NewStreamDecoder()
	if err := stream.Feed(firstBytes); err != nil {
		t.Fatal(err)
	}
	first, err := stream.FinishAAL5()
	if err != nil {
		t.Fatal(err)
	}
	if err := stream.Feed(secondBytes); err != nil {
		t.Fatal(err)
	}
	second, err := stream.FinishAAL5()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(first.Payload, []byte{0x01, 0x02, 0x03}) {
		t.Fatalf("first payload changed: %x", first.Payload)
	}
	if len(second.Payload) != 100 {
		t.Fatalf("second payload length=%d", len(second.Payload))
	}
}

func TestStreamLimit(t *testing.T) {
	stream, err := NewStreamDecoderWithLimit(5)
	if err != nil {
		t.Fatal(err)
	}
	if err := stream.Feed([]byte{1, 2, 3, 4}); err != nil {
		t.Fatal(err)
	}
	if err := stream.Feed([]byte{5, 6}); !errors.Is(err, ErrPacketTooLarge) {
		t.Fatalf("err=%v", err)
	}
	if stream.Len() != 4 {
		t.Fatalf("len=%d", stream.Len())
	}
	if _, err := stream.FinishAAL5(); !errors.Is(err, ErrAAL5Alignment) {
		t.Fatalf("finish err=%v", err)
	}
	if stream.Len() != 0 {
		t.Fatalf("len after finish=%d", stream.Len())
	}

	for _, limit := range []int{0, -1, MaxPacketSize + 1} {
		if _, err := NewStreamDecoderWithLimit(limit); !errors.Is(err, ErrInvalidLimit) {
			t.Fatalf("limit %d: err=%v", limit, err)
		}
	}
}

func TestStreamErrorSameAcrossChunking(t *testing.T) {
	tooLong := []byte{0x00, 0x00, 0x00, 0x00, 0x03}
	for cut := 0; cut <= len(tooLong); cut++ {
		stream := NewStreamDecoder()
		if err := stream.Feed(tooLong[:cut]); err != nil {
			t.Fatal(err)
		}
		if err := stream.Feed(tooLong[cut:]); err != nil {
			t.Fatal(err)
		}
		if _, err := stream.FinishFrameRelay(); !errors.Is(err, ErrAddressTooLong) {
			t.Fatalf("cut %d: err=%v", cut, err)
		}
	}

	aal5, err := EncodeAAL5([]byte{1, 2, 3})
	if err != nil {
		t.Fatal(err)
	}
	binary.BigEndian.PutUint16(aal5[len(aal5)-6:len(aal5)-4], uint16(len(aal5)-7))
	for cut := 0; cut <= len(aal5); cut++ {
		stream := NewStreamDecoder()
		if err := stream.Feed(aal5[:cut]); err != nil {
			t.Fatal(err)
		}
		if err := stream.Feed(aal5[cut:]); err != nil {
			t.Fatal(err)
		}
		if _, err := stream.FinishAAL5WithOptions(AAL5Options{SkipCRC: true}); !errors.Is(err, ErrAAL5Length) {
			t.Fatalf("cut %d: err=%v", cut, err)
		}
	}
}

func feedRandomChunks(t *testing.T, packet []byte, rng *rand.Rand) *StreamDecoder {
	t.Helper()
	stream := NewStreamDecoder()
	for offset := 0; offset < len(packet); {
		remaining := len(packet) - offset
		size := rng.Intn(remaining) + 1
		if err := stream.Feed(packet[offset : offset+size]); err != nil {
			t.Fatalf("offset %d size %d: %v", offset, size, err)
		}
		offset += size
	}
	return stream
}

func assertSameFrameRelay(t *testing.T, got, want FrameRelayFrame) {
	t.Helper()
	if got.Address.Length != want.Address.Length || got.Address.DLCI != want.Address.DLCI {
		t.Fatalf("address got=%+v want=%+v", got.Address, want.Address)
	}
	if got.ControlLength != want.ControlLength || !bytes.Equal(got.Control, want.Control) {
		t.Fatalf("control got=%x want=%x", got.Control, want.Control)
	}
	if got.NLPID != want.NLPID || got.HasSNAP != want.HasSNAP || got.SNAP != want.SNAP {
		t.Fatalf("header got npid=%#x snap=%+v want npid=%#x snap=%+v", got.NLPID, got.SNAP, want.NLPID, want.SNAP)
	}
	if got.HeaderLength != want.HeaderLength || !bytes.Equal(got.Payload, want.Payload) {
		t.Fatalf("body got header=%d len=%d want header=%d len=%d",
			got.HeaderLength, len(got.Payload), want.HeaderLength, len(want.Payload))
	}
}

func assertSameAAL5(t *testing.T, got, want AAL5PDU) {
	t.Helper()
	if got.Trailer != want.Trailer {
		t.Fatalf("trailer got=%+v want=%+v", got.Trailer, want.Trailer)
	}
	if !bytes.Equal(got.Payload, want.Payload) || !bytes.Equal(got.Padding, want.Padding) {
		t.Fatalf("payload/padding mismatch")
	}
}
