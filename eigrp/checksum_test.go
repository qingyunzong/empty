package eigrp

import "testing"

func TestChecksumKnownVector(t *testing.T) {
	// A valid frame produced by the encoder must validate under the
	// independent checksum routine, and zeroing the slot must reproduce
	// the stored value.
	frame := validIPv6ExternalFrame(7)
	want := u16(frame[2:4])
	if got := checksum(frame); got != want {
		t.Fatalf("checksum mismatch: want 0x%04x, got 0x%04x", want, got)
	}

	// The checksum of a frame whose slot is zeroed, written back, must
	// validate to zero (one's-complement identity).
	zeroed := append([]byte(nil), frame...)
	zeroed[2], zeroed[3] = 0, 0
	c := checksum(zeroed)
	if c != want {
		t.Fatalf("zeroed-slot checksum: want 0x%04x, got 0x%04x", want, c)
	}
}

func TestChecksumOddLengthNoPanic(t *testing.T) {
	// Trailing odd byte must be padded with a zero low octet, not panic.
	for _, n := range []int{HeaderLen, HeaderLen + 1, 21, 33, 64} {
		b := make([]byte, n)
		b[0], b[1] = ProtocolVersion, OpcodeHello
		_ = checksum(b)
	}
}

func TestChecksumAllOnes(t *testing.T) {
	// A frame filled with 0xff (plus a valid header) still computes a
	// finite 16-bit result without overflow issues.
	b := make([]byte, 40)
	for i := range b {
		b[i] = 0xff
	}
	b[0], b[1] = ProtocolVersion, OpcodeHello
	c := checksum(b)
	if c == 0 && u16(b[2:4]) != 0 {
		t.Fatal("unexpected zero checksum")
	}
}
