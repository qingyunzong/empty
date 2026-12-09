package streamcodec

import (
	"bytes"
	"errors"
	"testing"
)

func buildSPD(t *testing.T) *SPD {
	t.Helper()
	s := &SPD{}
	s.Raw[0] = 0x08
	s.Raw[1] = 0x10 // revision 1.0
	s.Raw[2] = DRAMTypeDDR5
	s.Raw[3] = 0x02
	for i := 4; i < 510; i++ {
		s.Raw[i] = byte(i * 7)
	}
	for i := 512; i < 1022; i++ {
		s.Raw[i] = byte(i * 3)
	}
	s.SealCRCs()
	return s
}

func TestSPDRoundTrip(t *testing.T) {
	s := buildSPD(t)
	parsed, err := ParseSPD(s.Bytes())
	if err != nil {
		t.Fatalf("parse: %v", err)
	}
	if !bytes.Equal(parsed.Bytes(), s.Bytes()) {
		t.Fatalf("round trip mismatch")
	}
	maj, min := parsed.Revision()
	if maj != 1 || min != 0 {
		t.Fatalf("revision = %d.%d, want 1.0", maj, min)
	}
	if parsed.ModuleType() != 0x02 {
		t.Fatalf("module type = %#x", parsed.ModuleType())
	}
}

func TestSPDBadLength(t *testing.T) {
	s := buildSPD(t)
	for _, n := range []int{0, 512, 1023, 1025, 2048} {
		buf := make([]byte, n)
		copy(buf, s.Bytes())
		if _, err := ParseSPD(buf); !errors.Is(err, ErrBadLength) {
			t.Fatalf("len %d: want ErrBadLength, got %v", n, err)
		}
	}
}

func TestSPDCRCMismatch(t *testing.T) {
	s := buildSPD(t)
	for _, idx := range []int{100, 509, 700, 1021} {
		bad := s.Bytes()
		bad[idx] ^= 0x01
		if _, err := ParseSPD(bad); !errors.Is(err, ErrCRC) {
			t.Fatalf("flip at %d: want ErrCRC, got %v", idx, err)
		}
	}
}

func TestSPDUnsupportedDRAM(t *testing.T) {
	s := buildSPD(t)
	raw := s.Bytes()
	raw[2] = 0x11 // DDR4
	if _, err := ParseSPD(raw); !errors.Is(err, ErrUnsupportedDRAM) {
		t.Fatalf("want ErrUnsupportedDRAM, got %v", err)
	}
}

func TestSPDSealAfterMutation(t *testing.T) {
	s := buildSPD(t)
	s.Raw[100] ^= 0xFF
	if _, err := ParseSPD(s.Bytes()); !errors.Is(err, ErrCRC) {
		t.Fatalf("want ErrCRC before seal, got %v", err)
	}
	s.SealCRCs()
	if _, err := ParseSPD(s.Bytes()); err != nil {
		t.Fatalf("parse after seal: %v", err)
	}
}
