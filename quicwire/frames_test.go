package quicwire

import (
	"bytes"
	"errors"
	"reflect"
	"testing"
)

func roundTrip(t *testing.T, f Frame) Frame {
	t.Helper()
	wire, err := MarshalFrame(f)
	if err != nil {
		t.Fatalf("marshal %T: %v", f, err)
	}
	got, n, err := ParseFrame(wire)
	if err != nil {
		t.Fatalf("parse %T (%x): %v", f, wire, err)
	}
	if n != len(wire) {
		t.Fatalf("%T consumed %d of %d", f, n, len(wire))
	}
	return got
}

func TestAllFrameRoundTrips(t *testing.T) {
	token := [16]byte{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}
	challenge := [8]byte{9, 8, 7, 6, 5, 4, 3, 2}

	frames := []Frame{
		PaddingFrame{},
		PingFrame{},
		HandshakeDoneFrame{},
		&ResetStreamFrame{StreamID: 7, AppCode: 42, FinalSize: 1000},
		&StopSendingFrame{StreamID: 99, AppCode: 13},
		&AckFrame{LargestAcked: 100, FirstAckRange: 10},
		&AckFrame{
			LargestAcked:  100,
			FirstAckRange: 5,
			Ranges: []AckRange{
				{End: 80, AckRange: 2},
				{End: 10, AckRange: 3},
			},
			ECNCounts: &ECNCounts{ECT0: 1, ECT1: 2, ECNCE: 3},
		},
		&CryptoFrame{Offset: 512, Data: []byte("tls handshake bytes")},
		&CryptoFrame{Offset: 0, Data: nil},
		&NewTokenFrame{Token: []byte("future-initial-token")},
		&StreamFrame{StreamID: 4, Offset: 0, Data: []byte("hi"), Fin: true, LenPresent: true},
		&StreamFrame{StreamID: 4, Offset: 64, Data: []byte("off+len"), Fin: false, LenPresent: true, OffsetPresent: true},
		&MaxDataFrame{MaximumData: MaxVarInt},
		&MaxStreamDataFrame{StreamID: 3, MaximumData: 987654},
		&MaxStreamsFrame{MaximumStreams: 1 << 60, Bidi: true},
		&MaxStreamsFrame{MaximumStreams: 12, Bidi: false},
		&DataBlockedFrame{MaximumData: 55},
		&StreamDataBlockedFrame{StreamID: 8, MaximumData: 56},
		&StreamsBlockedFrame{MaximumStreams: 64, Bidi: true},
		&StreamsBlockedFrame{MaximumStreams: 64, Bidi: false},
		&NewConnectionIDFrame{
			RetirePriorTo:       2,
			Sequence:            5,
			ConnectionID:        []byte{0xde, 0xad, 0xbe, 0xef},
			StatelessResetToken: token,
		},
		&RetireConnectionIDFrame{Sequence: 11},
		&PathChallengeFrame{Data: challenge},
		&PathResponseFrame{Data: challenge},
		&ConnectionCloseFrame{Application: false, Code: 0x10, FrameType: TypeCrypto, Reason: []byte("nope")},
		&ConnectionCloseFrame{Application: true, Code: 0x80, Reason: nil},
	}

	// Marshal all into one packet and parse sequentially.
	packet := make([]byte, 0, 1024)
	for _, f := range frames {
		var err error
		packet, err = AppendFrame(packet, f)
		if err != nil {
			t.Fatalf("append %T: %v", f, err)
		}
	}

	rest := packet
	for _, want := range frames {
		got, n, err := ParseFrame(rest)
		if err != nil {
			t.Fatalf("sequential parse before %T: %v", want, err)
		}
		if !framesEqual(got, want) {
			t.Fatalf("frame mismatch:\n got  %#v\n want %#v", got, want)
		}
		rest = rest[n:]
	}
	if len(rest) != 0 {
		t.Fatalf("%d trailing bytes", len(rest))
	}

	// Standalone round trip for every frame too.
	for _, f := range frames {
		got := roundTrip(t, f)
		if !framesEqual(got, f) {
			t.Fatalf("standalone mismatch:\n got  %#v\n want %#v", got, f)
		}
	}
}

func framesEqual(a, b Frame) bool {
	return reflect.DeepEqual(a, b)
}

func TestLenlessStreamFrameConsumesRest(t *testing.T) {
	// Type 0x0c = STREAM | OFF (no LEN), data runs to packet end.
	wire, err := AppendVarInt(nil, 4)
	if err != nil {
		t.Fatal(err)
	}
	off, err := AppendVarInt(nil, 16)
	if err != nil {
		t.Fatal(err)
	}
	packet := append([]byte{TypeStream | StreamOff}, wire...)
	packet = append(packet, off...)
	packet = append(packet, []byte("rest-of-packet")...)

	f, n, err := ParseFrame(packet)
	if err != nil {
		t.Fatal(err)
	}
	sf := f.(*StreamFrame)
	if sf.LenPresent || sf.Fin || string(sf.Data) != "rest-of-packet" || sf.Offset != 16 {
		t.Fatalf("bad lenless frame: %#v", sf)
	}
	if n != len(packet) {
		t.Fatalf("consumed %d of %d", n, len(packet))
	}
}

func TestPaddingMixedWithIllegalType(t *testing.T) {
	// Legal padding, then a PING, then reserved type 0x1f.
	packet := []byte{0x00, 0x00, 0x01, 0x1f}
	rest := packet
	wants := []Frame{PaddingFrame{}, PaddingFrame{}, PingFrame{}}
	for i, want := range wants {
		f, n, err := ParseFrame(rest)
		if err != nil {
			t.Fatal(err)
		}
		if !framesEqual(f, want) {
			t.Fatalf("frame %d = %#v", i, f)
		}
		rest = rest[n:]
	}
	if _, _, err := ParseFrame(rest); !errors.Is(err, ErrUnknownFrameType) {
		t.Fatalf("reserved type err=%v, want ErrUnknownFrameType", err)
	}
}

func TestTruncatedPacketsNeverPanic(t *testing.T) {
	base, err := MarshalFrame(&NewConnectionIDFrame{
		RetirePriorTo:       1,
		Sequence:            2,
		ConnectionID:        []byte{1, 2, 3, 4, 5},
		StatelessResetToken: [16]byte{},
	})
	if err != nil {
		t.Fatal(err)
	}
	for cut := 0; cut < len(base); cut++ {
		if _, _, err := ParseFrame(base[:cut]); err == nil {
			t.Fatalf("truncated at %d unexpectedly parsed", cut)
		}
	}

	// Empty and one-byte inputs across every frame type byte.
	for typ := 0; typ < 256; typ++ {
		_, _, _ = ParseFrame([]byte{byte(typ)})
		_, _, _ = ParseFrame(nil)
	}
}

func TestVarIntTooLargeRejectedOnEncode(t *testing.T) {
	bad := []Frame{
		&MaxDataFrame{MaximumData: MaxVarInt + 1},
		&ResetStreamFrame{StreamID: MaxVarInt + 1},
		&AckFrame{LargestAcked: MaxVarInt + 1, FirstAckRange: 0},
	}
	for _, f := range bad {
		if _, err := MarshalFrame(f); !errors.Is(err, ErrVarIntTooLarge) {
			t.Fatalf("%T encode err=%v", f, err)
		}
	}
}

func TestNilFrameRejected(t *testing.T) {
	var f *PingFrame
	if _, err := AppendFrame(nil, f); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("nil frame err=%v", err)
	}
}

func TestMaxStreamsLimitEnforced(t *testing.T) {
	if _, err := MarshalFrame(&MaxStreamsFrame{MaximumStreams: TypeMaxStreamsLimit + 1}); !errors.Is(err, ErrInvalidFrame) {
		t.Fatal("over-limit MAX_STREAMS encoded")
	}
	bad, err := AppendVarInt(nil, TypeMaxStreamsLimit+1)
	if err != nil {
		t.Fatal(err)
	}
	wire := append([]byte{TypeMaxStreamsBidi}, bad...)
	if _, _, err := ParseFrame(wire); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("parse over-limit MAX_STREAMS err=%v", err)
	}
}

func TestNewConnectionIDValidation(t *testing.T) {
	longCID := bytes.Repeat([]byte{1}, maxConnectionIDLength+1)
	f := &NewConnectionIDFrame{Sequence: 1, ConnectionID: longCID}
	if _, err := MarshalFrame(f); !errors.Is(err, ErrInvalidConnectionID) {
		t.Fatalf("long CID err=%v", err)
	}
	f2 := &NewConnectionIDFrame{RetirePriorTo: 9, Sequence: 1, ConnectionID: []byte{1}}
	if _, err := MarshalFrame(f2); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("retire>seq err=%v", err)
	}
}
