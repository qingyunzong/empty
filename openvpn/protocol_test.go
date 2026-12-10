package openvpn

import (
	"bytes"
	"errors"
	"io"
	"reflect"
	"testing"
)

func testSessionID(value byte) [SessionIDSize]byte {
	var session [SessionIDSize]byte
	for index := range session {
		session[index] = value + byte(index)
	}
	return session
}

func sampleFrames() []*Frame {
	clientSession := testSessionID(0x10)
	serverSession := testSessionID(0x40)
	remoteSession := testSessionID(0x80)

	return []*Frame{
		{
			Opcode:  OpPDataV1,
			KeyID:   3,
			Payload: []byte("data-v1-payload"),
		},
		{
			Opcode:  OpPDataV2,
			KeyID:   7,
			PeerID:  0x123456,
			Payload: []byte("data-v2-payload"),
		},
		{
			Opcode:    OpPControlHardResetClientV2,
			KeyID:     0,
			SessionID: clientSession,
		},
		{
			Opcode:          OpPControlV1,
			KeyID:           2,
			SessionID:       clientSession,
			AckIDs:          []uint32{10, 11},
			RemoteSessionID: remoteSession,
			ControlPacketID: 100,
			Payload:         []byte("CLIENT-HELLO"),
		},
		{
			Opcode:          OpPAckV1,
			KeyID:           1,
			SessionID:       serverSession,
			AckIDs:          []uint32{1, 2, 3},
			RemoteSessionID: remoteSession,
		},
		{
			Opcode:    OpPAckV1,
			KeyID:     0,
			SessionID: clientSession,
		},
		{
			Opcode:          OpPControlHardResetServerV2,
			KeyID:           0,
			SessionID:       serverSession,
			AckIDs:          []uint32{1},
			RemoteSessionID: clientSession,
			ControlPacketID: 1,
		},
		{
			Opcode:          OpPControlSoftResetV1,
			KeyID:           5,
			SessionID:       serverSession,
			ControlPacketID: 7,
			Payload:         []byte("soft-reset"),
		},
	}
}

func concatenatedSampleStream(t *testing.T) []byte {
	t.Helper()
	var stream []byte
	for _, frame := range sampleFrames() {
		wire, err := EncodeFrame(frame)
		if err != nil {
			t.Fatalf("EncodeFrame(%s): %v", frame.Opcode, err)
		}
		stream = append(stream, wire...)
	}
	return stream
}

func TestOpcodeBits(t *testing.T) {
	cases := []struct {
		firstByte byte
		opcode    Opcode
		keyID     uint8
	}{
		{0x08, OpPDataV1, 0},
		{0x1b, OpPControlHardResetClientV2, 3},
		{0x20, OpPControlHardResetServerV2, 0},
		{0x28, OpPControlSoftResetV1, 0},
		{0x32, OpPControlV1, 2},
		{0x38, OpPAckV1, 0},
		{0x4f, OpPDataV2, 7},
	}

	for _, tc := range cases {
		if got := Opcode(tc.firstByte >> 3); got != tc.opcode {
			t.Errorf("first byte %#02x opcode = %s, want %s", tc.firstByte, got, tc.opcode)
		}
		if got := tc.firstByte & 0x07; got != tc.keyID {
			t.Errorf("first byte %#02x key_id = %d, want %d", tc.firstByte, got, tc.keyID)
		}

		frame := &Frame{Opcode: tc.opcode, KeyID: tc.keyID}
		if got := frame.WireFirstByte(); got != tc.firstByte {
			t.Errorf("WireFirstByte() = %#02x, want %#02x", got, tc.firstByte)
		}
	}
}

func TestEncodeParseRoundTrip(t *testing.T) {
	for _, want := range sampleFrames() {
		wire, err := EncodeFrame(want)
		if err != nil {
			t.Fatalf("EncodeFrame(%s): %v", want.Opcode, err)
		}
		if len(wire) < LengthPrefixSize {
			t.Fatalf("encoded wire too short: %d", len(wire))
		}
		if gotLength := int(uint16(wire[0])<<8 | uint16(wire[1])); gotLength != len(wire)-LengthPrefixSize {
			t.Fatalf("TCP length prefix = %d, want %d", gotLength, len(wire)-LengthPrefixSize)
		}

		got, err := ParseFrame(wire[LengthPrefixSize:])
		if err != nil {
			t.Fatalf("ParseFrame(%s): %v", want.Opcode, err)
		}
		if got.Opcode != want.Opcode || got.KeyID != want.KeyID {
			t.Fatalf("header = %s/key %d, want %s/key %d", got.Opcode, got.KeyID, want.Opcode, want.KeyID)
		}
		if got.SessionID != want.SessionID {
			t.Errorf("SessionID = %x, want %x", got.SessionID, want.SessionID)
		}
		if !reflect.DeepEqual(got.AckIDs, want.AckIDs) {
			t.Errorf("AckIDs = %v, want %v", got.AckIDs, want.AckIDs)
		}
		if got.RemoteSessionID != want.RemoteSessionID {
			t.Errorf("RemoteSessionID = %x, want %x", got.RemoteSessionID, want.RemoteSessionID)
		}
		if got.ControlPacketID != want.ControlPacketID {
			t.Errorf("ControlPacketID = %d, want %d", got.ControlPacketID, want.ControlPacketID)
		}
		if got.PeerID != want.PeerID {
			t.Errorf("PeerID = %#x, want %#x", got.PeerID, want.PeerID)
		}
		if !bytes.Equal(got.Payload, want.Payload) {
			t.Errorf("Payload = %q, want %q", got.Payload, want.Payload)
		}

		rewire, err := EncodeFrame(got)
		if err != nil {
			t.Fatalf("re-encode parsed %s: %v", got.Opcode, err)
		}
		if !bytes.Equal(rewire, wire) {
			t.Fatalf("re-encoded bytes differ for %s\nfirst:  %x\nsecond: %x", want.Opcode, wire, rewire)
		}
	}
}

func TestAckCouplingAndControlOffset(t *testing.T) {
	session := testSessionID(0x11)
	remote := testSessionID(0x22)

	withAck := &Frame{
		Opcode:          OpPControlV1,
		KeyID:           1,
		SessionID:       session,
		AckIDs:          []uint32{0x01020304, 0x05060708},
		RemoteSessionID: remote,
		ControlPacketID: 0x0a0b0c0d,
		Payload:         []byte("tail"),
	}
	wire, err := EncodeFrame(withAck)
	if err != nil {
		t.Fatal(err)
	}
	frame, err := ParseFrame(wire[LengthPrefixSize:])
	if err != nil {
		t.Fatal(err)
	}

	wantHeaderSize := 1 + SessionIDSize + 1 + 2*AckIDSize + SessionIDSize + ControlIDSize
	if frame.HeaderSize != wantHeaderSize {
		t.Fatalf("HeaderSize = %d, want %d", frame.HeaderSize, wantHeaderSize)
	}
	if frame.ControlPacketID != 0x0a0b0c0d {
		t.Fatalf("ControlPacketID = %#x", frame.ControlPacketID)
	}
	if !bytes.Equal(frame.Payload, []byte("tail")) {
		t.Fatalf("Payload = %q", frame.Payload)
	}
	if !frame.HasRemoteSession() {
		t.Fatal("HasRemoteSession() = false for non-empty ACK array")
	}

	withoutAck := []byte{
		byte(OpPControlV1)<<3 | 1,
	}
	withoutAck = append(withoutAck, session[:]...)
	withoutAck = append(withoutAck, 0)
	withoutAck = append(withoutAck, 0, 0, 0, 7)
	withoutAck = append(withoutAck, 'x')

	frame, err = ParseFrame(withoutAck)
	if err != nil {
		t.Fatal(err)
	}
	if frame.RemoteSessionID != ([SessionIDSize]byte{}) {
		t.Fatalf("zero ACK count must omit remote session, got %x", frame.RemoteSessionID)
	}
	if frame.ControlPacketID != 7 {
		t.Fatalf("ControlPacketID = %d, want 7", frame.ControlPacketID)
	}
	if frame.HeaderSize != 1+SessionIDSize+1+ControlIDSize {
		t.Fatalf("HeaderSize = %d", frame.HeaderSize)
	}
	if !bytes.Equal(frame.Payload, []byte("x")) {
		t.Fatalf("Payload = %q", frame.Payload)
	}
}

func TestDataV2PeerIDOffset(t *testing.T) {
	raw := []byte{byte(OpPDataV2)<<3 | 5}
	raw = append(raw, 0xab, 0xcd, 0xef)
	raw = append(raw, []byte("encrypted")...)

	frame, err := ParseFrame(raw)
	if err != nil {
		t.Fatal(err)
	}
	if frame.PeerID != 0xabcdef {
		t.Fatalf("PeerID = %#x", frame.PeerID)
	}
	if frame.HeaderSize != 4 {
		t.Fatalf("HeaderSize = %d, want 4", frame.HeaderSize)
	}
	if string(frame.Payload) != "encrypted" {
		t.Fatalf("Payload = %q", frame.Payload)
	}

	if _, err := EncodeFrame(&Frame{Opcode: OpPDataV2, PeerID: MaxPeerID + 1}); !errors.Is(err, ErrPeerIDTooLarge) {
		t.Fatalf("PeerID overflow error = %v, want ErrPeerIDTooLarge", err)
	}
}

func TestTruncatedAndMalformedFrames(t *testing.T) {
	stream := concatenatedSampleStream(t)

	if _, err := NewDecoder(bytes.NewReader(stream[:1])).Next(); !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("partial length prefix error = %v, want io.ErrUnexpectedEOF", err)
	}

	prefix, _ := AppendTCPBytes(nil, make([]byte, 16))
	if _, err := NewDecoder(bytes.NewReader(prefix[:LengthPrefixSize+3])).Next(); !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("partial body error = %v, want io.ErrUnexpectedEOF", err)
	}

	missingRemote := []byte{byte(OpPControlV1) << 3}
	missingSession := testSessionID(1)
	missingRemote = append(missingRemote, missingSession[:]...)
	missingRemote = append(missingRemote, 1)
	missingRemote = append(missingRemote, 0, 0, 0, 1)
	wire, err := AppendTCPBytes(nil, missingRemote)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := DecodeTCPStream(wire); !errors.Is(err, ErrTruncatedFrame) {
		t.Fatalf("missing remote session error = %v, want ErrTruncatedFrame", err)
	}

	if _, err := ParseFrame(nil); !errors.Is(err, ErrEmptyFrame) {
		t.Fatalf("empty frame error = %v", err)
	}

	limited, err := NewDecoderWithLimit(bytes.NewReader(prefix), 4)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := limited.Next(); !errors.Is(err, ErrFrameTooLarge) {
		t.Fatalf("limit error = %v, want ErrFrameTooLarge", err)
	}
}

func TestEncoderWriterAndAppendTCPBytes(t *testing.T) {
	var output bytes.Buffer
	encoder := NewEncoder(&output)
	frame := sampleFrames()[3]
	if err := encoder.Encode(frame); err != nil {
		t.Fatal(err)
	}

	decoded, err := DecodeTCPStream(output.Bytes())
	if err != nil {
		t.Fatal(err)
	}
	if len(decoded) != 1 || !bytes.Equal(decoded[0].Payload, frame.Payload) {
		t.Fatalf("encoder stream decoded %d frames", len(decoded))
	}

	inner := []byte{0x08, 0x01, 0x02}
	wire, err := AppendTCPBytes(nil, inner)
	if err != nil {
		t.Fatal(err)
	}
	if want := []byte{0x00, 0x03, 0x08, 0x01, 0x02}; !bytes.Equal(wire, want) {
		t.Fatalf("AppendTCPBytes = %x, want %x", wire, want)
	}
}
