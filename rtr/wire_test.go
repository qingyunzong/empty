package rtr

import (
	"bytes"
	"encoding/binary"
	"errors"
	"testing"
)

func TestWireLayoutMatchesRFC(t *testing.T) {
	// Hand-built IPv4 Prefix PDU per RFC 8210 section 5.6.
	want := []byte{
		0, 4, // version, type
		0, 0, // reserved
		0, 0, 0, 20, // length
		1, 24, 24, 0, // flags, prefix length, max length, zero
		192, 0, 2, 0, // IPv4 prefix
		0x00, 0x00, 0xfd, 0xe8, // ASN 65000
	}
	got, err := Encode(&IPv4Prefix{
		Flags: FlagAnnounce, PrefixLen: 24, MaxLen: 24,
		AutonomousSystem: 65000,
		Prefix:           [4]byte{192, 0, 2, 0},
	})
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(got, want) {
		t.Fatalf("IPv4 wire mismatch:\n got %v\n want %v", got, want)
	}

	// End of Data: Session ID reuses the reserved header octets.
	eod, err := Encode(&EndOfData{SessionID: 0xabcd, Serial: 1, Interval: 2, Retry: 3, Expire: 4})
	if err != nil {
		t.Fatal(err)
	}
	if binary.BigEndian.Uint16(eod[2:4]) != 0xabcd {
		t.Fatalf("session id offset wrong: % x", eod)
	}
	if binary.BigEndian.Uint32(eod[4:8]) != 24 {
		t.Fatalf("length offset wrong: % x", eod)
	}
}

// TestFrameAndStreamRejectParity ensures the slice decoder and the
// streaming decoder surface the same sentinel for every corruption.
func TestFrameAndStreamRejectParity(t *testing.T) {
	good, _ := buildMixedStream(t)
	corruptions := []struct {
		name string
		mut  func([]byte)
		want error
	}{
		{"version", func(b []byte) { b[0] = 5 }, ErrBadVersion},
		{"type", func(b []byte) { b[1] = 200 }, ErrUnknownType},
		{"reserved", func(b []byte) { b[2] = 1 }, ErrReserved},
		{"length", func(b []byte) { b[7] = 250 }, ErrBadLength},
	}
	for _, tc := range corruptions {
		t.Run(tc.name, func(t *testing.T) {
			bad := append([]byte(nil), good...)
			tc.mut(bad)
			// Pad so a tampered length is fully present for the frame path.
			bad = append(bad, make([]byte, 256)...)

			_, _, frameErr := DecodeFrame(bad)
			if !errors.Is(frameErr, tc.want) {
				t.Fatalf("frame: want %v got %v", tc.want, frameErr)
			}
			res := collectStream(t, bytes.NewReader(bad))
			if !errors.Is(res.err, tc.want) {
				t.Fatalf("stream: want %v got %v", tc.want, res.err)
			}
			if res.offset != 0 {
				t.Fatalf("rejection offset = %d, want 0", res.offset)
			}
		})
	}
}

func TestWritePDUAndEncoder(t *testing.T) {
	var direct, buffered bytes.Buffer
	for _, p := range samplePDUs() {
		if _, err := WritePDU(&direct, p); err != nil {
			t.Fatal(err)
		}
	}
	enc := NewEncoder(&buffered)
	for _, p := range samplePDUs() {
		if err := enc.Write(p); err != nil {
			t.Fatal(err)
		}
	}
	if !bytes.Equal(direct.Bytes(), buffered.Bytes()) {
		t.Fatal("WritePDU and Encoder produced different streams")
	}
}
