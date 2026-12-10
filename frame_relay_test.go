package framecodec

import (
	"bytes"
	"errors"
	"testing"
)

func TestQ922AddressLengths(t *testing.T) {
	const dlci = uint16(0x123)

	for length := 2; length <= 4; length++ {
		address, err := EncodeQ922Address(dlci, length)
		if err != nil {
			t.Fatalf("EncodeQ922Address(%d): %v", length, err)
		}
		parsed, offset, err := ParseQ922Address(append(address, 0xAA))
		if err != nil {
			t.Fatalf("ParseQ922Address length %d: %v", length, err)
		}
		if offset != length {
			t.Fatalf("length %d: offset=%d", length, offset)
		}
		if parsed.Length != length {
			t.Fatalf("length %d: parsed length=%d", length, parsed.Length)
		}
		if parsed.DLCI != dlci {
			t.Fatalf("length %d: DLCI=%#x", length, parsed.DLCI)
		}
		for i := 0; i < length-1; i++ {
			if parsed.Bytes[i]&0x01 != 0 {
				t.Fatalf("length %d: octet %d has EA=1", length, i)
			}
		}
		if parsed.Bytes[length-1]&0x01 == 0 {
			t.Fatalf("length %d: final octet has EA=0", length)
		}
	}
}

func TestQ922AddressRejectsMissingEA(t *testing.T) {
	cases := [][]byte{
		{0x00, 0x00, 0x00, 0x00},
		{0x00, 0x00, 0x00, 0x00, 0x01},
	}
	for _, packet := range cases {
		if _, _, err := ParseQ922Address(packet); !errors.Is(err, ErrAddressTooLong) {
			t.Fatalf("packet %x: err=%v, want ErrAddressTooLong", packet, err)
		}
	}
}

func TestQ922AddressRejectsShortAndTruncated(t *testing.T) {
	if _, _, err := ParseQ922Address(nil); !errors.Is(err, ErrTruncated) {
		t.Fatalf("empty: err=%v", err)
	}
	if _, _, err := ParseQ922Address([]byte{0x01}); !errors.Is(err, ErrAddressTooShort) {
		t.Fatalf("one octet EA=1: err=%v", err)
	}
	if _, _, err := ParseQ922Address([]byte{0x00}); !errors.Is(err, ErrTruncated) {
		t.Fatalf("truncated: err=%v", err)
	}
}

func TestDecodeFrameRelayUI(t *testing.T) {
	payload := []byte{0x45, 0x00, 0x00, 0x20, 0xde, 0xad, 0xbe, 0xef}
	frameBytes, err := EncodeFrameRelay(0x123, 0xCC, payload)
	if err != nil {
		t.Fatal(err)
	}

	frame, err := DecodeFrameRelay(frameBytes)
	if err != nil {
		t.Fatal(err)
	}
	if frame.Address.Length != 2 || frame.Address.DLCI != 0x123 {
		t.Fatalf("address=%+v", frame.Address)
	}
	if frame.ControlLength != 1 || !bytes.Equal(frame.Control, []byte{0x03}) {
		t.Fatalf("control length=%d bytes=%x", frame.ControlLength, frame.Control)
	}
	if frame.NLPID != 0xCC || frame.HasSNAP {
		t.Fatalf("NLPID=%#x SNAP=%v", frame.NLPID, frame.HasSNAP)
	}
	if frame.HeaderLength != 5 {
		t.Fatalf("header length=%d", frame.HeaderLength)
	}
	if !bytes.Equal(frame.Payload, payload) {
		t.Fatalf("payload=%x", frame.Payload)
	}
}

func TestDecodeFrameRelayAddressTwoThroughFour(t *testing.T) {
	payload := []byte{0x01, 0x02, 0x03}

	for length := 2; length <= 4; length++ {
		address, err := EncodeQ922Address(0x3FF, length)
		if err != nil {
			t.Fatal(err)
		}
		packet := append(append(address, 0x03, 0x00, 0xCC), payload...)
		frame, err := DecodeFrameRelay(packet)
		if err != nil {
			t.Fatalf("address length %d: %v", length, err)
		}
		if frame.Address.Length != length || frame.Address.DLCI != 0x3FF {
			t.Fatalf("address length %d: %+v", length, frame.Address)
		}
		if !bytes.Equal(frame.Payload, payload) {
			t.Fatalf("address length %d: payload=%x", length, frame.Payload)
		}
	}
}

func TestDecodeFrameRelayTwoOctetControl(t *testing.T) {
	address, err := EncodeQ922Address(7, 2)
	if err != nil {
		t.Fatal(err)
	}
	packet := append(append(address, 0x00, 0x01, 0xCC), 0xAA, 0xBB)
	frame, err := DecodeFrameRelay(packet)
	if err != nil {
		t.Fatal(err)
	}
	if frame.ControlLength != 2 || !bytes.Equal(frame.Control, []byte{0x00, 0x01}) {
		t.Fatalf("control length=%d bytes=%x", frame.ControlLength, frame.Control)
	}
	if frame.NLPID != 0xCC || !bytes.Equal(frame.Payload, []byte{0xAA, 0xBB}) {
		t.Fatalf("NLPID=%#x payload=%x", frame.NLPID, frame.Payload)
	}
}

func TestDecodeFrameRelaySNAP(t *testing.T) {
	payload := []byte{0x00, 0x26, 0x08, 0x00}
	frameBytes, err := EncodeFrameRelaySNAP(0x10, [3]byte{0x00, 0x80, 0xC2}, 0x0001, payload)
	if err != nil {
		t.Fatal(err)
	}
	frame, err := DecodeFrameRelay(frameBytes)
	if err != nil {
		t.Fatal(err)
	}
	if frame.NLPID != 0 || !frame.HasSNAP {
		t.Fatalf("NLPID=%#x SNAP=%v", frame.NLPID, frame.HasSNAP)
	}
	if frame.SNAP.OUI != [3]byte{0x00, 0x80, 0xC2} || frame.SNAP.PID != 1 {
		t.Fatalf("SNAP=%+v", frame.SNAP)
	}
	if !bytes.Equal(frame.Payload, payload) {
		t.Fatalf("payload=%x", frame.Payload)
	}
}

func TestDecodeFrameRelayRejectsMalformedHeaders(t *testing.T) {
	address, err := EncodeQ922Address(1, 2)
	if err != nil {
		t.Fatal(err)
	}
	base := append(address, 0x03, 0x00)
	cases := []struct {
		name string
		data []byte
		want error
	}{
		{"bad pad", append(append([]byte{}, address...), 0x03, 0x01, 0xCC), ErrBadPad},
		{"missing control", append([]byte{}, address...), ErrTruncated},
		{"missing pad", append(append([]byte{}, address...), 0x03), ErrTruncated},
		{"missing NLPID", append([]byte{}, base...), ErrTruncated},
		{"truncated SNAP", append(append([]byte{}, base...), 0x00, 0x01, 0x02, 0x03, 0x04), ErrBadSNAP},
		{"too long address", []byte{0x00, 0x00, 0x00, 0x00, 0x03}, ErrAddressTooLong},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := DecodeFrameRelay(tc.data); !errors.Is(err, tc.want) {
				t.Fatalf("err=%v, want %v", err, tc.want)
			}
		})
	}
}

func TestEncodeQ922AddressRejectsInvalidInput(t *testing.T) {
	if _, err := EncodeQ922Address(0x400, 2); !errors.Is(err, ErrInvalidDLCI) {
		t.Fatalf("DLCI: err=%v", err)
	}
	for _, length := range []int{0, 1, 5} {
		if _, err := EncodeQ922Address(1, length); !errors.Is(err, ErrInvalidAddress) {
			t.Fatalf("length %d: err=%v", length, err)
		}
	}
}

func TestFrameRelayPacketTooLarge(t *testing.T) {
	packet := make([]byte, MaxPacketSize+1)
	if _, err := DecodeFrameRelay(packet); !errors.Is(err, ErrPacketTooLarge) {
		t.Fatalf("err=%v", err)
	}
}
