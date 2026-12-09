package llmnr

import (
	"errors"
	"testing"
)

func TestLabelAndNameLimits(t *testing.T) {
	// On the wire a 64-octet length byte (0x40) is a reserved label type.
	pkt := newBuilder(1, 0, 1, 0, 0, 0).
		raw([]byte{64}).raw(make([]byte, 64)).endName().u16(TypeA).u16(ClassIN).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrReservedLabelType) {
		t.Fatalf("got %v want ErrReservedLabelType", err)
	}

	// Build a chain of 63-octet labels whose wire length passes 255:
	// four labels => 4*64 + 1 = 257 octets.
	b := newBuilder(1, 0, 1, 0, 0, 0)
	for i := 0; i < 4; i++ {
		b.raw([]byte{63}).raw(bytes63())
	}
	b.endName().u16(TypeA).u16(ClassIN)
	if _, err := Decode(b.buf); !errors.Is(err, ErrNameTooLong) {
		t.Fatalf("got %v want ErrNameTooLong", err)
	}
}

func bytes63() []byte {
	out := make([]byte, 63)
	for i := range out {
		out[i] = 'x'
	}
	return out
}

func TestReservedLabelType(t *testing.T) {
	// 0x40 marks a reserved/extended label type.
	pkt := newBuilder(1, 0, 1, 0, 0, 0).
		raw([]byte{0x40, 0x01, 'a', 0}).u16(TypeA).u16(ClassIN).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrReservedLabelType) {
		t.Fatalf("got %v want ErrReservedLabelType", err)
	}
}

func TestCompressionPointerValidation(t *testing.T) {
	// Pointer offset 200 lies beyond the packet end.
	pkt := newBuilder(1, FlagQR, 1, 0, 0, 0).
		raw([]byte{0xC0, 200}).u16(TypeA).u16(ClassIN).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrPointerOutOfBounds) {
		t.Fatalf("end-spanning pointer: got %v", err)
	}

	// Pointer into the fixed header is illegal.
	pkt = newBuilder(1, FlagQR, 1, 0, 0, 0).
		raw([]byte{0xC0, 0x05}).u16(TypeA).u16(ClassIN).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrPointerOutOfBounds) {
		t.Fatalf("header pointer: got %v", err)
	}

	// Forward pointer cannot form a cycle-safe chain.
	pkt = newBuilder(1, FlagQR, 1, 0, 0, 0).
		raw([]byte{0xC0, 0x20}).u16(TypeA).u16(ClassIN).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrPointerForward) &&
		!errors.Is(err, ErrPointerOutOfBounds) {
		t.Fatalf("forward pointer: got %v", err)
	}

	// Direct self loop at offset 12: pointer >= position => rejected.
	pkt = newBuilder(1, FlagQR, 1, 0, 0, 0).
		raw([]byte{0xC0, 0x0C}).u16(TypeA).u16(ClassIN).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrPointerForward) {
		t.Fatalf("self loop: got %v", err)
	}

	// Two-node loop: offset 12 -> 14 -> 12. The second pointer is forward
	// relative to position 14 and rejected before any dereference loop.
	pkt = newBuilder(1, FlagQR, 1, 0, 0, 0).
		raw([]byte{0xC0, 0x0E, 0xC0, 0x0C}).u16(TypeA).u16(ClassIN).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrPointerForward) {
		t.Fatalf("two-node loop: got %v", err)
	}
}

func TestValidCompressionRoundtrip(t *testing.T) {
	// Offset 12 is the start of the question name "host".
	pkt := newBuilder(1, FlagQR, 1, 1, 0, 0).
		label("host").endName().u16(TypeA).u16(ClassIN).
		raw([]byte{0xC0, 0x0C}).u16(TypeA).u16(ClassIN).u32(60).
		u16(4).raw([]byte{192, 0, 2, 1}).buf
	msg, err := Decode(pkt)
	if err != nil {
		t.Fatalf("compressed decode: %v", err)
	}
	if got := msg.Answers[0].Name.String(); got != "host" {
		t.Fatalf("compressed name = %q", got)
	}
	if !msg.Answers[0].Name.Equal(msg.Questions[0].Name) {
		t.Fatal("compressed name does not equal question name")
	}
}

func TestResourceBoundaries(t *testing.T) {
	// Declared RDATA length crosses the packet end.
	pkt := newBuilder(1, FlagQR, 0, 1, 0, 0).
		label("host").endName().u16(TypeA).u16(ClassIN).u32(10).
		u16(10).raw([]byte{1, 2, 3}).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrRDataOutOfBounds) {
		t.Fatalf("rdata: got %v", err)
	}

	// Truncated fixed record header.
	pkt = newBuilder(1, FlagQR, 0, 1, 0, 0).
		label("host").endName().u16(TypeA).u16(ClassIN).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrTruncated) {
		t.Fatalf("record header: got %v", err)
	}

	// Trailing bytes after all declared sections.
	pkt = append(validResponse(), 0xAA)
	if _, err := Decode(pkt); !errors.Is(err, ErrTrailingBytes) {
		t.Fatalf("trailing: got %v", err)
	}

	// Question fixed fields truncated.
	pkt = newBuilder(1, 0, 1, 0, 0, 0).label("host").endName().u16(TypeA).buf
	if _, err := Decode(pkt); !errors.Is(err, ErrTruncated) {
		t.Fatalf("question tail: got %v", err)
	}
}

func TestNewNameValidation(t *testing.T) {
	if _, err := NewName([]byte("")); !errors.Is(err, ErrNameEmpty) {
		t.Fatalf("empty label: %v", err)
	}
	if _, err := NewName(make([]byte, 64)); !errors.Is(err, ErrLabelTooLong) {
		t.Fatalf("long label: %v", err)
	}

	root, err := NewName()
	if err != nil || !root.IsRoot() || root.String() != "." {
		t.Fatalf("root name: %v %v", root, err)
	}

	name := MustName("host", "example", "com")
	if name.Len() != 3 || name.String() != "host.example.com" || name.WireLen() != 18 {
		t.Fatalf("built name wrong: %q len=%d wire=%d", name, name.Len(), name.WireLen())
	}
	if !name.Equal(MustName("HOST", "Example", "COM")) {
		t.Fatal("case-insensitive equality failed")
	}
}
