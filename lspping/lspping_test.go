package lspping

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math/rand"
	"net/netip"
	"sync"
	"testing"
)

// sampleRequest builds a valid echo request carrying several FEC types.
func sampleRequest(tb testing.TB) *Message {
	tb.Helper()
	return &Message{
		Header: Header{
			MessageType:    MessageTypeEchoRequest,
			ReplyMode:      ReplyModeUDP,
			SenderHandle:   0xdeadbeef,
			SequenceNumber: 42,
			Nonce:          0x01020304,
		},
		FECStack: []FEC{
			{Type: FECTypeLDPv4Prefix, Prefix: netip.MustParsePrefix("10.0.0.0/8")},
			{Type: FECTypeVPNv4Prefix, RouteDistinguisher: 0x0001000200030004,
				Prefix: netip.MustParsePrefix("192.168.0.0/24")},
			{Type: FECTypeRSVPv4LSP,
				TunnelEndpoint:   netip.MustParseAddr("203.0.113.1"),
				TunnelID:         7,
				ExtendedTunnelID: netip.MustParseAddr("203.0.113.1"),
				SenderAddress:    netip.MustParseAddr("198.51.100.2"),
				LSPID:            9},
			{Type: FECTypeLDPv6Prefix, Prefix: netip.MustParsePrefix("2001:db8::/32")},
			{Type: FECTypeL2VPNEndpoint, RouteDistinguisher: 0x1, SenderVEID: 100,
				ReceiverVEID: 200, Encapsulation: 19},
			{Type: FECTypeNil, Label: 0x000abcde},
		},
		TLVs: []TLV{
			{Type: TLVTypePad, Value: []byte{0xaa, 0xbb, 0xcc}}, // exercises padding
		},
	}
}

func TestRoundTrip(t *testing.T) {
	msg := sampleRequest(t)
	raw, err := msg.Marshal()
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	got, err := Decode(raw)
	if err != nil {
		t.Fatalf("Decode: %v", err)
	}
	if got.MessageType != msg.MessageType || got.ReplyMode != msg.ReplyMode ||
		got.SenderHandle != msg.SenderHandle || got.SequenceNumber != msg.SequenceNumber ||
		got.Nonce != msg.Nonce {
		t.Fatalf("header mismatch: %+v vs %+v", got.Header, msg.Header)
	}
	if len(got.FECStack) != len(msg.FECStack) {
		t.Fatalf("FEC count %d, want %d", len(got.FECStack), len(msg.FECStack))
	}
	for i := range msg.FECStack {
		want, g := msg.FECStack[i], got.FECStack[i]
		if g.Type != want.Type || g.Prefix != want.Prefix ||
			g.RouteDistinguisher != want.RouteDistinguisher ||
			g.TunnelEndpoint != want.TunnelEndpoint || g.TunnelID != want.TunnelID ||
			g.ExtendedTunnelID != want.ExtendedTunnelID || g.SenderAddress != want.SenderAddress ||
			g.LSPID != want.LSPID || g.SenderVEID != want.SenderVEID ||
			g.ReceiverVEID != want.ReceiverVEID || g.Encapsulation != want.Encapsulation ||
			g.Label != want.Label {
			t.Fatalf("FEC %d mismatch:\n got %+v\nwant %+v", i, g, want)
		}
	}
	// The extra Pad TLV survives the round trip.
	var pad *TLV
	for i := range got.TLVs {
		if got.TLVs[i].Type == TLVTypePad {
			pad = &got.TLVs[i]
		}
	}
	if pad == nil || !bytes.Equal(pad.Value, []byte{0xaa, 0xbb, 0xcc}) {
		t.Fatalf("Pad TLV lost: %+v", got.TLVs)
	}
}

func validFrame(t *testing.T) []byte {
	t.Helper()
	raw, err := sampleRequest(t).Marshal()
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	return raw
}

func TestDecodeRejectsBadVersion(t *testing.T) {
	for _, v := range []uint16{0, 2, 0xffff} {
		raw := validFrame(t)
		binary.BigEndian.PutUint16(raw[0:2], v)
		if _, err := Decode(raw); !errors.Is(err, ErrBadVersion) {
			t.Fatalf("version %d: got %v, want ErrBadVersion", v, err)
		}
	}
}

func TestDecodeRejectsBadMessageType(t *testing.T) {
	for _, mt := range []byte{0, 3, 4, 128, 255} {
		raw := validFrame(t)
		raw[4] = mt
		if _, err := Decode(raw); !errors.Is(err, ErrBadMessageType) {
			t.Fatalf("message type %d: got %v, want ErrBadMessageType", mt, err)
		}
	}
}

func TestDecodeRejectsBadReplyMode(t *testing.T) {
	for _, rm := range []byte{0, 5, 6, 128, 255} {
		raw := validFrame(t)
		raw[5] = rm
		if _, err := Decode(raw); !errors.Is(err, ErrBadReplyMode) {
			t.Fatalf("reply mode %d: got %v, want ErrBadReplyMode", rm, err)
		}
	}
}

func TestDecodeRejectsSubTLVOverflow(t *testing.T) {
	raw := validFrame(t)
	// Locate the Target FEC Stack TLV value (first TLV after header).
	if typ := binary.BigEndian.Uint16(raw[HeaderLen : HeaderLen+2]); typ != TLVTypeTargetFECStack {
		t.Fatalf("unexpected first TLV type %d", typ)
	}
	// Corrupt the first sub-TLV's declared length to overflow the outer TLV.
	binary.BigEndian.PutUint16(raw[HeaderLen+6:HeaderLen+8], 0xff00)
	if _, err := Decode(raw); !errors.Is(err, ErrSubTLVOverflow) {
		t.Fatalf("got %v, want ErrSubTLVOverflow", err)
	}
}

func TestDecodeRejectsOuterTLVOverflow(t *testing.T) {
	raw := validFrame(t)
	// Outer Target FEC Stack TLV declares more than the message holds.
	binary.BigEndian.PutUint16(raw[HeaderLen+2:HeaderLen+4], 0xff00)
	if _, err := Decode(raw); !errors.Is(err, ErrTLVOverflow) {
		t.Fatalf("got %v, want ErrTLVOverflow", err)
	}
}

func TestDecodeRejectsBadFECLength(t *testing.T) {
	raw := validFrame(t)
	// First sub-TLV is LDP IPv4 (must be 5 octets); declare 4 instead and
	// shrink the outer TLV accordingly so only the length check can fail.
	binary.BigEndian.PutUint16(raw[HeaderLen+6:HeaderLen+8], 4)
	outer := int(binary.BigEndian.Uint16(raw[HeaderLen+2 : HeaderLen+4]))
	binary.BigEndian.PutUint16(raw[HeaderLen+2:HeaderLen+4], uint16(outer-4))
	raw = append(raw[:HeaderLen+4+outer-4], raw[HeaderLen+4+outer:]...)
	if _, err := Decode(raw); !errors.Is(err, ErrFECLength) {
		t.Fatalf("got %v, want ErrFECLength", err)
	}
}

func TestDecodeRejectsBadPrefixLength(t *testing.T) {
	raw := validFrame(t)
	// First sub-TLV is LDP IPv4 prefix; prefix length octet at value+4.
	raw[HeaderLen+4+4+4] = 33
	if _, err := Decode(raw); !errors.Is(err, ErrFECPrefixLen) {
		t.Fatalf("got %v, want ErrFECPrefixLen", err)
	}
}

func TestDecodeRejectsMissingFECStack(t *testing.T) {
	// An echo request whose only TLV is a Pad TLV.
	raw := make([]byte, HeaderLen+8)
	binary.BigEndian.PutUint16(raw[0:2], Version)
	raw[4] = byte(MessageTypeEchoRequest)
	raw[5] = byte(ReplyModeUDP)
	binary.BigEndian.PutUint16(raw[HeaderLen:HeaderLen+2], TLVTypePad)
	binary.BigEndian.PutUint16(raw[HeaderLen+2:HeaderLen+4], 4)
	if _, err := Decode(raw); !errors.Is(err, ErrMissingFECStack) {
		t.Fatalf("got %v, want ErrMissingFECStack", err)
	}
}

func TestDecodeTruncationSweep(t *testing.T) {
	raw := validFrame(t)
	// Lengths that end exactly on a TLV boundary remain valid messages.
	boundary := map[int]bool{HeaderLen: false} // header alone lacks the FEC stack
	for off := HeaderLen; off < len(raw); {
		l := int(binary.BigEndian.Uint16(raw[off+2 : off+4]))
		off += 4 + l + (4-l&3)&3
		boundary[off] = true
	}
	for n := 0; n < len(raw); n++ {
		_, err := Decode(raw[:n])
		if boundary[n] {
			continue // valid either way; must simply not panic
		}
		if err == nil {
			t.Fatalf("truncated to %d octets: expected error", n)
		}
	}
}

func TestDecodeMutationSweep(t *testing.T) {
	raw := validFrame(t)
	rng := rand.New(rand.NewSource(1))
	for i := 0; i < 20000; i++ {
		m := append([]byte(nil), raw...)
		for j := 0; j < 1+rng.Intn(4); j++ {
			m[rng.Intn(len(m))] = byte(rng.Intn(256))
		}
		_, _ = Decode(m) // must never panic
	}
}

func TestStrictPadding(t *testing.T) {
	raw := validFrame(t)
	// The Pad TLV (type 3, length 3) sits at the end; its pad octet is the
	// last byte of the frame.
	raw[len(raw)-1] = 0xff
	if _, err := Decode(raw); err != nil {
		t.Fatalf("non-strict decode should ignore padding: %v", err)
	}
	if _, err := (Decoder{StrictPadding: true}).Decode(raw); !errors.Is(err, ErrNonZeroPadding) {
		t.Fatalf("got %v, want ErrNonZeroPadding", err)
	}
}

func TestDecodeConcurrent(t *testing.T) {
	raw := validFrame(t)
	bad := append([]byte(nil), raw...)
	bad[5] = 99
	var wg sync.WaitGroup
	for g := 0; g < 32; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < 2000; i++ {
				m, err := Decode(raw)
				if err != nil {
					t.Errorf("decode valid frame: %v", err)
					return
				}
				if len(m.FECStack) != 6 {
					t.Errorf("FEC count %d", len(m.FECStack))
					return
				}
				if _, err := Decode(bad); !errors.Is(err, ErrBadReplyMode) {
					t.Errorf("decode bad frame: %v", err)
					return
				}
			}
		}(g)
	}
	wg.Wait()
}

func FuzzDecode(f *testing.F) {
	raw, err := sampleRequest(f).Marshal()
	if err != nil {
		f.Fatalf("Marshal: %v", err)
	}
	f.Add(raw)
	f.Add([]byte{})
	f.Add(make([]byte, HeaderLen))
	f.Fuzz(func(t *testing.T, data []byte) {
		_, _ = Decode(data)                                // must never panic
		_, _ = (Decoder{StrictPadding: true}).Decode(data) // must never panic
	})
}
