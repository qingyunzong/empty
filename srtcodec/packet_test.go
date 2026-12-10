package srtcodec

import (
	"bytes"
	"errors"
	"testing"
)

func mustEncode(t testing.TB, p *Packet) []byte {
	t.Helper()
	raw, err := Encode(p)
	if err != nil {
		t.Fatalf("encode %s: %v", p.Type, err)
	}
	return raw
}

func samplePackets() []*Packet {
	return []*Packet{
		{
			Type:          PacketData,
			SeqNo:         12345,
			Socket:        999,
			Position:      PositionSolo,
			Order:         true,
			MessageNumber: 777,
			Payload:       []byte("hello srt"),
		},
		{
			Type:          PacketData,
			SeqNo:         7,
			Socket:        42,
			Position:      PositionFirst,
			MessageNumber: 88,
			DataExt: &DataExtension{
				Type:   DataExtFEC,
				Length: 2,
				Data:   []byte{0xde, 0xad, 0xbe, 0xef, 0x01, 0x02, 0x03, 0x04},
			},
			Payload: []byte{0xaa, 0xbb},
		},
		{
			Type:          PacketData,
			SeqNo:         8,
			Socket:        42,
			Position:      PositionMiddle,
			MessageNumber: 88,
			Payload:       bytes.Repeat([]byte{0x7f}, 137),
		},
		{
			Type:   PacketHandshake,
			SeqNo:  0,
			Socket: 77,
			Handshake: &Handshake{
				Version:       0x01050000,
				ISN:           1234567,
				MTU:           1500,
				FlowWindow:    8192,
				HandshakeType: 1,
				SocketID:      555,
				SynCookie:     0xfeedface,
				PeerIP:        0x0a000001,
				PeerPort:      9000,
				Extensions: []HandshakeTLV{
					{Type: 1, Length: 4, Value: []byte{0, 0, 0, 1}},
					{Type: 2, Length: 8, Value: []byte{1, 2, 3, 4, 5, 6, 7, 8}},
				},
			},
		},
		{Type: PacketKeepAlive, SeqNo: 3, Socket: 77},
		{
			Type:   PacketACK,
			SeqNo:  9,
			Socket: 77,
			ACK: &ACKInfo{
				LastACKedSeq: 4242,
				RTT:          100,
				RTTVariance:  12,
				BufAvail:     65536,
				RecvRate:     1200000,
				EstLinkCap:   5000000,
			},
		},
		{
			Type:   PacketNAK,
			SeqNo:  11,
			Socket: 77,
			NAK: []NAKRange{
				{First: 5, Last: 5},
				{First: 10, Last: 12},
				{First: 100, Last: 100},
				{First: 200, Last: 205},
			},
		},
		{Type: PacketShutdown, SeqNo: 12, Socket: 77},
	}
}

func TestRoundTripAllTypes(t *testing.T) {
	for _, original := range samplePackets() {
		raw := mustEncode(t, original)
		if len(raw) < HeaderSize {
			t.Fatalf("%s: encoded frame too short: %d", original.Type, len(raw))
		}
		decoded, err := ParsePacket(raw)
		if err != nil {
			t.Fatalf("%s: parse: %v", original.Type, err)
		}
		reencoded, err := Encode(decoded)
		if err != nil {
			t.Fatalf("%s: re-encode: %v", original.Type, err)
		}
		if original.Type == PacketData && original.DataExt != nil {
			// Data extensions are parsed explicitly, not by ParsePacket.
			continue
		}
		if !bytes.Equal(raw, reencoded) {
			t.Fatalf("%s: round trip mismatch\nwant %x\n got %x", original.Type, raw, reencoded)
		}
	}
}

func TestDataExtensionRoundTrip(t *testing.T) {
	original := samplePackets()[1]
	raw := mustEncode(t, original)
	got, err := ParsePacket(raw)
	if err != nil {
		t.Fatal(err)
	}
	ext, payload, err := ParseDataExtension(got.Position, got.Payload)
	if err != nil {
		t.Fatalf("explicit extension parse: %v", err)
	}
	if ext.Type != original.DataExt.Type || ext.Length != original.DataExt.Length ||
		!bytes.Equal(ext.Data, original.DataExt.Data) {
		t.Fatalf("extension mismatch: %+v", ext)
	}
	if !bytes.Equal(payload, original.Payload) {
		t.Fatalf("payload mismatch: %x", payload)
	}

	if _, _, err := ParseDataExtension(PositionMiddle, got.Payload); !errors.Is(err, ErrMalformed) {
		t.Fatalf("middle position: want malformed, got %v", err)
	}
	if _, _, err := ParseDataExtension(PositionSolo, got.Payload[:3]); !errors.Is(err, ErrTruncated) {
		t.Fatalf("short body: want truncated, got %v", err)
	}
	bad := append([]byte(nil), got.Payload...)
	bad[1] = 2 // unsupported extension type
	if _, _, err := ParseDataExtension(PositionSolo, bad); !errors.Is(err, ErrMalformed) {
		t.Fatalf("bad type: want malformed, got %v", err)
	}
	overflow := []byte{0, 1, 0, 2, 0, 0, 0, 0} // claims two words, one present
	if _, _, err := ParseDataExtension(PositionSolo, overflow); !errors.Is(err, ErrMalformed) {
		t.Fatalf("overflow: want malformed, got %v", err)
	}
}

func TestDataHeaderFlags(t *testing.T) {
	for _, pos := range []uint8{PositionMiddle, PositionFirst, PositionLast, PositionSolo} {
		for _, order := range []bool{false, true} {
			p := &Packet{
				Type:     PacketData,
				SeqNo:    0x7fffffff,
				Position: pos,
				Order:    order,
				Payload:  nil,
			}
			raw := mustEncode(t, p)
			got, err := ParsePacket(raw)
			if err != nil {
				t.Fatalf("pos=%d order=%v: %v", pos, order, err)
			}
			if got.Position != pos || got.Order != order {
				t.Fatalf("pos=%d order=%v: decoded flags pos=%d order=%v", pos, order, got.Position, got.Order)
			}
		}
	}
}

func TestFirstBitSwitch(t *testing.T) {
	data := mustEncode(t, &Packet{Type: PacketData, SeqNo: 1, Position: PositionSolo})
	ctrl := mustEncode(t, &Packet{Type: PacketKeepAlive, SeqNo: 1})
	if data[0]&0x80 != 0 {
		t.Fatal("data packet must clear the control bit")
	}
	if ctrl[0]&0x80 == 0 {
		t.Fatal("control packet must set the control bit")
	}
}

func TestParseMalformed(t *testing.T) {
	good := mustEncode(t, samplePackets()[3]) // handshake with TLVs
	nakGood := mustEncode(t, samplePackets()[5])

	cases := []struct {
		name string
		raw  []byte
		want error
	}{
		{"empty", []byte{}, ErrTruncated},
		{"short header", make([]byte, HeaderSize-1), ErrTruncated},
		{"unknown control type", controlPacket(0x7fff, nil), ErrUnsupportedType},
		{"unknown middle type", controlPacket(0x0042, nil), ErrUnsupportedType},
		{"keepalive with body", controlPacket(TypeKeepAlive, []byte{0, 0, 0, 1}), ErrMalformed},
		{"shutdown with body", controlPacket(TypeShutdown, []byte{0, 0, 0, 1}), ErrMalformed},
		{"ack short", controlPacket(TypeACK, make([]byte, ackCIFSize-4)), ErrTruncated},
		{"ack long", controlPacket(TypeACK, make([]byte, ackCIFSize+4)), ErrMalformed},
		{"handshake base short", controlPacket(TypeHandshake, make([]byte, handshakeBaseCIF-1)), ErrTruncated},
		{"handshake tlv unaligned", mutate(good, HeaderSize+handshakeBaseCIF+3, 3), ErrMalformed},
		{"handshake tlv zero type", mutate(good, HeaderSize+handshakeBaseCIF+1, 0), ErrMalformed},
		{"handshake tlv overflow", tlvOverflow(), ErrMalformed},
		{"handshake tlv half word", handshakeHalfWord(), ErrTruncated},
		{"nak unaligned", append(nakGood, 0), ErrMalformed},
		{"nak empty body", controlPacket(TypeNAK, nil), ErrTruncated},
		{"nak inverted range", nakInverted(), ErrMalformed},
		{"nak range missing end", nakMissingEnd(), ErrTruncated},
		{"nak overlapping", nakOverlapping(), ErrMalformed},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := ParsePacket(tc.raw); !errors.Is(err, tc.want) {
				t.Fatalf("want %v, got %v", tc.want, err)
			}
		})
	}
}

func TestEncodeRejects(t *testing.T) {
	cases := []struct {
		name string
		p    *Packet
	}{
		{"nil packet", nil},
		{"bad type", &Packet{Type: PacketType(99)}},
		{"data seq too large", &Packet{Type: PacketData, SeqNo: 0x80000000}},
		{"data bad position", &Packet{Type: PacketData, Position: 4}},
		{"ext on middle", &Packet{Type: PacketData, Position: PositionMiddle, DataExt: &DataExtension{Type: 1, Length: 1, Data: make([]byte, 4)}}},
		{"ext zero type", &Packet{Type: PacketData, Position: PositionSolo, DataExt: &DataExtension{Length: 1, Data: make([]byte, 4)}}},
		{"ext size mismatch", &Packet{Type: PacketData, Position: PositionSolo, DataExt: &DataExtension{Type: 1, Length: 2, Data: make([]byte, 4)}}},
		{"handshake nil body", &Packet{Type: PacketHandshake}},
		{"handshake bad tlv", &Packet{Type: PacketHandshake, Handshake: &Handshake{Extensions: []HandshakeTLV{{Type: 1, Length: 3, Value: make([]byte, 3)}}}}},
		{"ack nil body", &Packet{Type: PacketACK}},
		{"nak empty", &Packet{Type: PacketNAK}},
		{"nak inverted", &Packet{Type: PacketNAK, NAK: []NAKRange{{First: 9, Last: 8}}}},
		{"nak unsorted", &Packet{Type: PacketNAK, NAK: []NAKRange{{First: 5, Last: 5}, {First: 5, Last: 6}}}},
		{"keepalive body", &Packet{Type: PacketKeepAlive, Payload: []byte{1}}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := Encode(tc.p); err == nil {
				t.Fatal("expected error, got nil")
			}
		})
	}
}

// controlPacket builds a raw control frame with an arbitrary type and CIF,
// bypassing encoder validation so malformed inputs can be exercised.
func controlPacket(kind uint16, cif []byte) []byte {
	head := make([]byte, HeaderSize)
	head[0] = 0x80
	head[1] = byte(kind >> 8)
	head[3] = byte(kind)
	return append(head, cif...)
}

func mutate(raw []byte, idx int, value byte) []byte {
	out := append([]byte(nil), raw...)
	out[idx] = value
	return out
}

func tlvOverflow() []byte {
	cif := make([]byte, handshakeBaseCIF+4)
	cif[handshakeBaseCIF+1] = 1 // type 1
	cif[handshakeBaseCIF+2] = 0
	cif[handshakeBaseCIF+3] = 8 // claims 8 value bytes, none present
	return controlPacket(TypeHandshake, cif)
}

func nakInverted() []byte {
	cif := []byte{
		0x80, 0, 0, 10, // range starting at 10
		0, 0, 0, 9, // ending before start
	}
	return controlPacket(TypeNAK, cif)
}

func nakMissingEnd() []byte {
	return controlPacket(TypeNAK, []byte{0x80, 0, 0, 10})
}

func nakOverlapping() []byte {
	cif := []byte{
		0, 0, 0, 5,
		0x80, 0, 0, 5, // overlaps previous single
		0, 0, 0, 8,
	}
	return controlPacket(TypeNAK, cif)
}

func handshakeHalfWord() []byte {
	cif := make([]byte, handshakeBaseCIF+2)
	// Two trailing bytes cannot start a 4-byte TLV header.
	cif[handshakeBaseCIF] = 0
	cif[handshakeBaseCIF+1] = 1
	return controlPacket(TypeHandshake, cif)
}

func TestNoPanicOnJunk(t *testing.T) {
	junk := [][]byte{
		nil,
		make([]byte, 1),
		make([]byte, 3),
		make([]byte, 15),
		make([]byte, 16),
		{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
		bytes.Repeat([]byte{0x7f}, 256),
		bytes.Repeat([]byte{0xff}, 256),
	}
	for _, b := range junk {
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("panic on junk %x: %v", b, r)
				}
			}()
			_, _ = ParsePacket(b)
		}()
	}
}

func TestFrameErrorAndHelpers(t *testing.T) {
	withSize := &FrameError{Op: "decode", Err: ErrMalformed, At: 12, Size: 48}
	if !errors.Is(withSize, ErrMalformed) {
		t.Fatal("Unwrap must expose the sentinel error")
	}
	if withSize.Error() == "" {
		t.Fatal("empty error text")
	}
	noSize := &FrameError{Op: "decode", Err: ErrTruncated, At: 7, Size: -1}
	if !errors.Is(noSize, ErrTruncated) || noSize.Error() == "" {
		t.Fatal("size-less FrameError misbehaved")
	}
	if (&Packet{Type: PacketACK}).IsControl() {
		// sanity: control packet reports control
	} else {
		t.Fatal("ACK must report as control")
	}
	if (&Packet{Type: PacketData}).IsControl() {
		t.Fatal("data packet must not report as control")
	}
}
