package quicwire

import (
	"bytes"
	"errors"
	"io"
	"testing"
)

func TestCheckOffsetLength(t *testing.T) {
	if err := checkOffsetLength(MaxVarInt, 1); !errors.Is(err, ErrIntegerOverflow) {
		t.Fatalf("max+1 err=%v", err)
	}
	if err := checkOffsetLength(MaxVarInt-10, 11); !errors.Is(err, ErrIntegerOverflow) {
		t.Fatalf("boundary overflow err=%v", err)
	}
	if err := checkOffsetLength(MaxVarInt-10, 10); err != nil {
		t.Fatalf("exact fit err=%v", err)
	}
	if err := checkOffsetLength(0, MaxVarInt); err != nil {
		t.Fatalf("max length err=%v", err)
	}
}

func TestStreamCryptoOverflowWire(t *testing.T) {
	// CRYPTO frame with offset=2^62-1 and length=1.
	off, _ := AppendVarInt(nil, MaxVarInt)
	one, _ := AppendVarInt(nil, 1)
	wire := append([]byte{TypeCrypto}, off...)
	wire = append(wire, one...)
	wire = append(wire, 0x01)
	if _, _, err := ParseFrame(wire); !errors.Is(err, ErrIntegerOverflow) {
		t.Fatalf("crypto overflow err=%v", err)
	}

	// STREAM frame (with LEN) same shape.
	sid, _ := AppendVarInt(nil, 0)
	wire = append([]byte{TypeStream | StreamOff | StreamLen}, sid...)
	wire = append(wire, off...)
	wire = append(wire, one...)
	wire = append(wire, 0x01)
	if _, _, err := ParseFrame(wire); !errors.Is(err, ErrIntegerOverflow) {
		t.Fatalf("stream overflow err=%v", err)
	}

	// Encoder-side rejection mirrors the parser.
	if _, err := MarshalFrame(&CryptoFrame{Offset: MaxVarInt, Data: []byte{1}}); !errors.Is(err, ErrIntegerOverflow) {
		t.Fatal("crypto marshal overflow accepted")
	}
	if _, err := MarshalFrame(&StreamFrame{
		StreamID:   1,
		Offset:     MaxVarInt,
		Data:       []byte{1},
		LenPresent: true,
	}); !errors.Is(err, ErrIntegerOverflow) {
		t.Fatal("stream marshal overflow accepted")
	}

	// Huge advertised length with no backing bytes must error, not allocate.
	huge, _ := AppendVarInt(nil, MaxVarInt)
	wire = append([]byte{TypeCrypto}, 0x00)
	wire = append(wire, huge...)
	if _, _, err := ParseFrame(wire); err == nil {
		t.Fatal("huge length without data unexpectedly parsed")
	}
}

func TestAckUnderflow(t *testing.T) {
	largest, _ := AppendVarInt(nil, 10)
	tooBig, _ := AppendVarInt(nil, 11)
	zero, _ := AppendVarInt(nil, 0)
	wire := append([]byte{TypeAck}, largest...)
	wire = append(wire, tooBig...)
	wire = append(wire, zero...)
	if _, _, err := ParseFrame(wire); !errors.Is(err, ErrAckRangeUnderflow) {
		t.Fatalf("first-range underflow err=%v", err)
	}

	// A block whose GAP underflows below packet number zero.
	wire = append([]byte{TypeAck}, largest...)
	wire = append(wire, zero...) // first range -> smallest = 10
	cnt, _ := AppendVarInt(nil, 1)
	wire = append(wire, cnt...)
	gap, _ := AppendVarInt(nil, 10) // gap+1 = 11 > 10
	wire = append(wire, gap...)
	wire = append(wire, zero...)
	if _, _, err := ParseFrame(wire); !errors.Is(err, ErrAckRangeUnderflow) {
		t.Fatalf("gap underflow err=%v", err)
	}

	// Block length exceeding its own start.
	wire = append([]byte{TypeAck}, largest...)
	wire = append(wire, zero...)
	wire = append(wire, cnt...)
	wire = append(wire, zero...) // gap 0 -> block largest = 9
	blockLen, _ := AppendVarInt(nil, 10)
	wire = append(wire, blockLen...)
	if _, _, err := ParseFrame(wire); !errors.Is(err, ErrAckRangeUnderflow) {
		t.Fatalf("block length underflow err=%v", err)
	}

	// Encoder rechecks stored ranges.
	bad := &AckFrame{
		LargestAcked:  10,
		FirstAckRange: 11,
	}
	if _, err := MarshalFrame(bad); !errors.Is(err, ErrAckRangeUnderflow) {
		t.Fatalf("marshal first-range underflow err=%v", err)
	}
}

func TestAckCountSanity(t *testing.T) {
	// Count claims 50 ranges while no range bytes follow.
	largest, _ := AppendVarInt(nil, 100)
	zero, _ := AppendVarInt(nil, 0)
	cnt, _ := AppendVarInt(nil, 50)
	wire := append([]byte{TypeAck}, largest...)
	wire = append(wire, zero...)
	wire = append(wire, cnt...)
	if _, _, err := ParseFrame(wire); err == nil {
		t.Fatal("impossible ACK range count accepted without error")
	}

	// Stream mode: the same bytes mean "refill"; EOF must surface as
	// UnexpectedEOF rather than a panic or silent acceptance.
	r := NewStreamReader(bytes.NewReader(wire))
	if _, _, err := r.ReadFrame(); !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("stream truncated ACK err=%v", err)
	}
}

func TestPrefixAndReservedTypes(t *testing.T) {
	// Every legal prefix length with truncation at each position.
	for _, v := range []uint64{1, 100, 70000, MaxVarInt} {
		enc, _ := AppendVarInt(nil, v)
		for i := 1; i < len(enc); i++ {
			if _, _, err := ReadVarInt(enc[:i]); !errors.Is(err, ErrIncomplete) {
				t.Fatalf("prefix %x cut %d: %v", enc, i, err)
			}
		}
	}
	// Reserved 0x1f and unused 0x0f-family edge (0x0f itself is a STREAM).
	if _, _, err := ParseFrame([]byte{0x1f}); !errors.Is(err, ErrUnknownFrameType) {
		t.Fatalf("0x1f err=%v", err)
	}
}
