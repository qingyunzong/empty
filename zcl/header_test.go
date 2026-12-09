package zcl

import (
	"errors"
	"testing"
)

func TestHeaderThreeVsFiveByte(t *testing.T) {
	// Generic frame: exactly 3 bytes.
	fc, err := NewFrameControl(FrameTypeCluster, false, DirectionClientToServer, true)
	if err != nil {
		t.Fatalf("NewFrameControl: %v", err)
	}
	generic := Header{FrameControl: fc, SequenceNumber: 0x11, CommandID: 0x0a}
	raw, err := EncodeHeader(generic)
	if err != nil {
		t.Fatalf("encode generic: %v", err)
	}
	if len(raw) != 3 {
		t.Fatalf("generic header = %d bytes, want 3", len(raw))
	}
	dec, n, err := DecodeHeader(raw)
	if err != nil {
		t.Fatalf("decode generic: %v", err)
	}
	if n != 3 || dec != generic {
		t.Fatalf("generic roundtrip mismatch: %+v vs %+v", dec, generic)
	}

	// Manufacturer-specific frame: exactly 5 bytes and code preserved.
	fcM, err := NewFrameControl(FrameTypeProfile, true, DirectionServerToClient, false)
	if err != nil {
		t.Fatalf("NewFrameControl mfr: %v", err)
	}
	mfr := Header{FrameControl: fcM, ManufacturerCode: 0x1234,
		SequenceNumber: 0x22, CommandID: 0x01}
	rawM, err := EncodeHeader(mfr)
	if err != nil {
		t.Fatalf("encode mfr: %v", err)
	}
	if len(rawM) != 5 {
		t.Fatalf("mfr header = %d bytes, want 5", len(rawM))
	}
	if HeaderLen(fcM) != 5 || HeaderLen(fc) != 3 {
		t.Fatal("HeaderLen mismatch")
	}
	decM, n, err := DecodeHeader(rawM)
	if err != nil {
		t.Fatalf("decode mfr: %v", err)
	}
	if n != 5 || decM != mfr {
		t.Fatalf("mfr roundtrip mismatch: %+v vs %+v", decM, mfr)
	}
}

func TestHeaderTruncationIsPrefixStable(t *testing.T) {
	mfr := Header{
		FrameControl:     FrameControl(fcManufacturerBit),
		ManufacturerCode: 0xabcd,
		SequenceNumber:   1,
		CommandID:        2,
	}
	raw, err := EncodeHeader(mfr)
	if err != nil {
		t.Fatalf("encode: %v", err)
	}
	for i := 1; i < len(raw); i++ {
		if _, _, err := DecodeHeader(raw[:i]); !errors.Is(err, ErrTruncated) {
			t.Fatalf("prefix len %d: want ErrTruncated, got %v", i, err)
		}
	}
}

func TestHeaderManufacturerInconsistency(t *testing.T) {
	fcM, _ := NewFrameControl(FrameTypeProfile, true, 0, false)
	bad := Header{FrameControl: fcM, ManufacturerCode: 0}
	if _, err := EncodeHeader(bad); !errors.Is(err, ErrManufacturer) {
		t.Fatalf("zero mfr code: want ErrManufacturer, got %v", err)
	}

	fcG, _ := NewFrameControl(FrameTypeProfile, false, 0, false)
	bad2 := Header{FrameControl: fcG, ManufacturerCode: 0x0001}
	if _, err := EncodeHeader(bad2); !errors.Is(err, ErrManufacturer) {
		t.Fatalf("code without bit: want ErrManufacturer, got %v", err)
	}
}

func TestHeaderReservedAndFrameType(t *testing.T) {
	// Reserved bits set in frame control.
	if _, _, err := DecodeHeader([]byte{0xe0, 0, 0}); !errors.Is(err, ErrReserved) {
		t.Fatalf("reserved bits: want ErrReserved, got %v", err)
	}
	// Unassigned frame type 0x02.
	if _, _, err := DecodeHeader([]byte{0x02, 0, 0}); !errors.Is(err, ErrFrameType) {
		t.Fatalf("frame type 2: want ErrFrameType, got %v", err)
	}
	if _, err := NewFrameControl(3, false, 0, false); !errors.Is(err, ErrFrameType) {
		t.Fatalf("NewFrameControl type 3: want ErrFrameType, got %v", err)
	}
}
