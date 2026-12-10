package amqp

import (
	"bytes"
	"io"
	"testing"
)

func frameBytes(frameType byte, channel uint16, body []byte) []byte {
	size := frameHeaderSize + len(body)
	hdr := []byte{
		byte(size >> 24), byte(size >> 16), byte(size >> 8), byte(size),
		2, frameType, byte(channel >> 8), byte(channel),
	}
	return append(hdr, body...)
}

func TestProtocolHeaderAndFraming(t *testing.T) {
	open := NewOpen("container-1")
	body, err := MarshalValue(open)
	if err != nil {
		t.Fatal(err)
	}
	wire := append(append([]byte{}, ProtocolHeader[:]...), frameBytes(FrameTypeAMQP, 7, body)...)

	r := NewFrameReader(bytes.NewReader(wire), 0)
	if err := r.ReadProtocolHeader(); err != nil {
		t.Fatal(err)
	}
	frame, err := r.ReadFrame()
	if err != nil {
		t.Fatal(err)
	}
	if frame.Channel != 7 || frame.Type != FrameTypeAMQP {
		t.Fatalf("frame header = type %d channel %d", frame.Type, frame.Channel)
	}
	v, n, err := Decode(frame.Body)
	if err != nil {
		t.Fatal(err)
	}
	if n != len(frame.Body) {
		t.Fatalf("performative consumed %d of %d", n, len(frame.Body))
	}
	got, ok := v.(*Open)
	if !ok || got.ContainerID != "container-1" {
		t.Fatalf("decoded = %#v", v)
	}
}

func TestFrameWriterRoundTrip(t *testing.T) {
	var buf bytes.Buffer
	w := NewFrameWriter(&buf, 0)
	if err := w.WriteProtocolHeader(); err != nil {
		t.Fatal(err)
	}
	begin := NewBegin(1, 1000, 2000)
	if err := w.WriteValueFrame(FrameTypeAMQP, 3, begin, []byte("payload")); err != nil {
		t.Fatal(err)
	}

	r := NewFrameReader(&buf, 0)
	if err := r.ReadProtocolHeader(); err != nil {
		t.Fatal(err)
	}
	frame, err := r.ReadFrame()
	if err != nil {
		t.Fatal(err)
	}
	v, n, err := Decode(frame.Body)
	if err != nil {
		t.Fatal(err)
	}
	b := v.(*Begin)
	if b.NextOutgoingID != 1 || b.IncomingWindow != 1000 || b.OutgoingWindow != 2000 {
		t.Fatalf("begin decode = %#v", b)
	}
	if string(frame.Body[n:]) != "payload" {
		t.Fatalf("payload = %q", frame.Body[n:])
	}
}

func TestByteAtATimeStream(t *testing.T) {
	transfer := NewTransfer(42)
	body, err := MarshalValue(transfer)
	if err != nil {
		t.Fatal(err)
	}
	wire := frameBytes(FrameTypeAMQP, 0, body)
	r := NewFrameReader(&slowReader{data: wire}, 0)
	frame, err := r.ReadFrame()
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err := Decode(frame.Body); err != nil {
		t.Fatal(err)
	}
}

type slowReader struct{ data []byte }

func (s *slowReader) Read(p []byte) (int, error) {
	if len(s.data) == 0 {
		return 0, io.EOF
	}
	p[0] = s.data[0]
	s.data = s.data[1:]
	return 1, nil
}

func TestIllegalDOFF(t *testing.T) {
	wire := []byte{
		0, 0, 0, 10, // size 10
		1, // DOFF = 1 (illegal)
		0, 0, 0, 0, 0,
	}
	r := NewFrameReader(bytes.NewReader(wire), 0)
	if _, err := r.ReadFrame(); err == nil {
		t.Fatal("accepted DOFF < 2")
	}
}

func TestTruncatedAndOversizedFrames(t *testing.T) {
	// Declared size exceeds bytes present.
	wire := []byte{0, 0, 1, 0, 2, 0, 0, 0}
	r := NewFrameReader(bytes.NewReader(wire), 0)
	if _, err := r.ReadFrame(); err == nil {
		t.Fatal("accepted truncated frame")
	}

	// Declared size exceeds negotiated maximum.
	huge := frameBytes(0, 0, make([]byte, 1024))
	huge[0], huge[1], huge[2], huge[3] = 0, 1, 0, 0
	r = NewFrameReader(bytes.NewReader(huge), 4096)
	if _, err := r.ReadFrame(); err == nil {
		t.Fatal("accepted oversized frame")
	}

	// Size smaller than the 8-byte header.
	r = NewFrameReader(bytes.NewReader([]byte{0, 0, 0, 4, 2, 0, 0, 0}), 0)
	if _, err := r.ReadFrame(); err == nil {
		t.Fatal("accepted sub-header frame size")
	}
}

func TestBadProtocolHeader(t *testing.T) {
	r := NewFrameReader(bytes.NewReader([]byte("HTTP/1.1")), 0)
	if err := r.ReadProtocolHeader(); err == nil {
		t.Fatal("accepted non-AMQP header")
	}
}

func TestExtendedHeader(t *testing.T) {
	body := []byte{0xaa, 0xbb, 0xcc}
	ext := []byte{0x11, 0x22, 0x33, 0x00} // DOFF 3 => 12 header bytes incl. terminator
	size := doffBytes(3) + len(body)
	wire := []byte{
		byte(size >> 24), byte(size >> 16), byte(size >> 8), byte(size),
		3, 0, 0, 0,
	}
	wire = append(wire, ext...)
	wire = append(wire, body...)
	r := NewFrameReader(bytes.NewReader(wire), 0)
	frame, err := r.ReadFrame()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(frame.Body, body) {
		t.Fatalf("body after ext = % x", frame.Body)
	}
}

func doffBytes(doff int) int { return doff * 4 }
