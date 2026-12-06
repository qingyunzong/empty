package pfc

import (
	"bytes"
	"encoding/binary"
	"hash/crc32"
	"testing"
	"time"
)

func TestPFCFrameRoundTrip(t *testing.T) {
	src := MAC{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}
	f := NewPFCFrame(src)
	f.SetClassPause(0, 1)
	f.SetClassPause(2, 0xffff)
	f.SetClassPause(7, 0x0102)

	b, err := MarshalPFC(f)
	if err != nil {
		t.Fatalf("MarshalPFC: %v", err)
	}
	if len(b) != PFCFrameSize {
		t.Fatalf("frame length = %d, want %d", len(b), PFCFrameSize)
	}
	gotDst := MAC(b[0:6])
	if gotDst != PFCMulticastMAC {
		t.Fatalf("destination = %s, want %s", gotDst, PFCMulticastMAC)
	}
	if got := binary.BigEndian.Uint16(b[12:14]); got != PFCEtherType {
		t.Fatalf("EtherType = 0x%04x, want 0x%04x", got, PFCEtherType)
	}
	if got := binary.BigEndian.Uint16(b[14:16]); got != PFCOpcode {
		t.Fatalf("opcode = 0x%04x, want 0x%04x", got, PFCOpcode)
	}
	if got := binary.BigEndian.Uint16(b[16:18]); got != 0x0085 {
		t.Fatalf("class enable vector = 0x%04x, want 0x0085", got)
	}
	for tc, want := range []uint16{1, 0, 0xffff, 0, 0, 0, 0, 0x0102} {
		got := binary.BigEndian.Uint16(b[18+2*tc : 20+2*tc])
		if got != want {
			t.Fatalf("pause time[%d] = %d, want %d", tc, got, want)
		}
	}
	if got, want := binary.LittleEndian.Uint32(b[60:64]), crc32.ChecksumIEEE(b[:60]); got != want {
		t.Fatalf("FCS = 0x%08x, want 0x%08x", got, want)
	}

	decoded, err := ParsePFC(b)
	if err != nil {
		t.Fatalf("ParsePFC: %v", err)
	}
	if decoded != f {
		t.Fatalf("decoded frame differs:\n got %+v\nwant %+v", decoded, f)
	}
}

func TestPFCFrameRejectsCorruption(t *testing.T) {
	f := NewPFCFrame(MAC{1, 2, 3, 4, 5, 6})
	f.SetClassPause(3, 100)
	good, err := MarshalPFC(f)
	if err != nil {
		t.Fatalf("MarshalPFC: %v", err)
	}

	tests := []struct {
		name         string
		mutate       func([]byte)
		recomputeFCS bool
	}{
		{"short", func(b []byte) {}, false},
		{"fcs", func(b []byte) { b[60] ^= 1 }, false},
		{"ethertype", func(b []byte) { binary.BigEndian.PutUint16(b[12:14], 0x0800) }, true},
		{"opcode", func(b []byte) { binary.BigEndian.PutUint16(b[14:16], 0x0100) }, true},
		{"reserved-vector", func(b []byte) { b[16] = 1 }, true},
		{"padding", func(b []byte) { b[34] = 1 }, true},
		{"destination", func(b []byte) { b[0] = 0 }, true},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			b := append([]byte(nil), good...)
			tt.mutate(b)
			if tt.recomputeFCS {
				binary.LittleEndian.PutUint32(b[60:64], crc32.ChecksumIEEE(b[:60]))
			}
			if tt.name == "short" {
				b = b[:63]
			}
			if _, err := ParsePFC(b); err == nil {
				t.Fatal("ParsePFC accepted a corrupted frame")
			}
		})
	}
}

func TestPFCFrameClassHelpers(t *testing.T) {
	f := NewPFCFrame(MAC{})
	if f.ClassEnabled(-1) || f.ClassEnabled(8) {
		t.Fatal("out-of-range class unexpectedly enabled")
	}
	f.SetClassPause(5, 10)
	if !f.ClassEnabled(5) || f.PauseTime[5] != 10 {
		t.Fatal("SetClassPause did not set the class")
	}
	f.ClearClass(5)
	if f.ClassEnabled(5) || f.PauseTime[5] != 0 {
		t.Fatal("ClearClass did not clear the class")
	}
}

func TestPauseDuration(t *testing.T) {
	// One quantum is 512 bits. At 1 Gb/s this is exactly 512 ns.
	d, err := PauseDuration(10, 1_000_000_000)
	if err != nil {
		t.Fatalf("PauseDuration: %v", err)
	}
	if want := 10 * 512 * time.Nanosecond; d != want {
		t.Fatalf("duration = %v, want %v", d, want)
	}
	if _, err := PauseDuration(10, 0); err == nil {
		t.Fatal("zero link rate accepted")
	}
}

func TestPFCFramePaddingIsZeroAndStable(t *testing.T) {
	f := NewPFCFrame(MAC{0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff})
	b, err := MarshalPFC(f)
	if err != nil {
		t.Fatalf("MarshalPFC: %v", err)
	}
	if !bytes.Equal(b[34:60], make([]byte, 26)) {
		t.Fatal("padding is not zero")
	}
}

func TestMarshalPFCRejectsNonStandardDestination(t *testing.T) {
	f := NewPFCFrame(MAC{1, 2, 3, 4, 5, 6})
	f.Dst = MAC{0x00, 0x11, 0x22, 0x33, 0x44, 0x55}
	if _, err := MarshalPFC(f); err == nil {
		t.Fatal("MarshalPFC accepted a non-PFC destination address")
	}
}
