package framecodec

import (
	"bytes"
	"encoding/binary"
	"errors"
	"hash/crc32"
	"testing"
)

func TestAAL5RoundTrip(t *testing.T) {
	payload := bytes.Repeat([]byte{0xA5}, 100)
	pduBytes, err := EncodeAAL5(payload)
	if err != nil {
		t.Fatal(err)
	}
	pdu, err := DecodeAAL5(pduBytes)
	if err != nil {
		t.Fatal(err)
	}
	if pdu.Trailer.Length != uint16(len(payload)) {
		t.Fatalf("length=%d", pdu.Trailer.Length)
	}
	if len(pdu.Padding) != 36 {
		t.Fatalf("padding=%d", len(pdu.Padding))
	}
	if !bytes.Equal(pdu.Payload, payload) {
		t.Fatalf("payload mismatch")
	}
	if !bytes.Equal(pduBytes[len(pduBytes)-8:len(pduBytes)-4], []byte{0x00, 0x00, 0x00, 0x64}) {
		t.Fatalf("trailer prefix=%x", pduBytes[len(pduBytes)-8:len(pduBytes)-4])
	}
}

func TestAAL5PaddingBoundaries(t *testing.T) {
	for _, payloadLength := range []int{0, 1, 39, 40, 41, 87, 88, 89} {
		payload := bytes.Repeat([]byte{0x5A}, payloadLength)
		pduBytes, err := EncodeAAL5(payload)
		if err != nil {
			t.Fatalf("payload length %d: %v", payloadLength, err)
		}
		pdu, err := DecodeAAL5(pduBytes)
		if err != nil {
			t.Fatalf("payload length %d: %v", payloadLength, err)
		}
		if int(pdu.Trailer.Length) != payloadLength {
			t.Fatalf("payload length %d: trailer length=%d", payloadLength, pdu.Trailer.Length)
		}
		if len(pdu.Padding) > 47 {
			t.Fatalf("payload length %d: padding=%d", payloadLength, len(pdu.Padding))
		}
	}
}

func TestAAL5RejectsLengthBeyondBody(t *testing.T) {
	pduBytes, err := EncodeAAL5([]byte{0x01, 0x02, 0x03})
	if err != nil {
		t.Fatal(err)
	}
	bodyLength := len(pduBytes) - 8
	binary.BigEndian.PutUint16(pduBytes[len(pduBytes)-6:len(pduBytes)-4], uint16(bodyLength+1))

	if _, err := DecodeAAL5(pduBytes); !errors.Is(err, ErrAAL5Length) {
		t.Fatalf("err=%v, want ErrAAL5Length", err)
	}
}

func TestAAL5RejectsMaximumLengthInSmallPDU(t *testing.T) {
	pduBytes, err := EncodeAAL5(nil)
	if err != nil {
		t.Fatal(err)
	}
	binary.BigEndian.PutUint16(pduBytes[len(pduBytes)-6:len(pduBytes)-4], 0xFFFF)
	if _, err := DecodeAAL5(pduBytes); !errors.Is(err, ErrAAL5Length) {
		t.Fatalf("err=%v, want ErrAAL5Length", err)
	}
}

func TestAAL5AcceptsLengthEqualPhysicalBody(t *testing.T) {
	pduBytes, err := EncodeAAL5(bytes.Repeat([]byte{0x11}, 40))
	if err != nil {
		t.Fatal(err)
	}
	if len(pduBytes) != 48 {
		t.Fatalf("encoded length=%d", len(pduBytes))
	}
	binary.BigEndian.PutUint16(pduBytes[len(pduBytes)-6:len(pduBytes)-4], 40)
	fixAAL5CRC(pduBytes)

	pdu, err := DecodeAAL5(pduBytes)
	if err != nil {
		t.Fatal(err)
	}
	if len(pdu.Payload) != 40 || len(pdu.Padding) != 0 {
		t.Fatalf("payload=%d padding=%d", len(pdu.Payload), len(pdu.Padding))
	}
}

func TestAAL5RejectsExcessPadding(t *testing.T) {
	pduBytes, err := EncodeAAL5(bytes.Repeat([]byte{0x22}, 88))
	if err != nil {
		t.Fatal(err)
	}
	if len(pduBytes) != 96 {
		t.Fatalf("encoded length=%d", len(pduBytes))
	}
	binary.BigEndian.PutUint16(pduBytes[len(pduBytes)-6:len(pduBytes)-4], 0)
	if _, err := DecodeAAL5WithOptions(pduBytes, AAL5Options{SkipCRC: true}); !errors.Is(err, ErrAAL5Padding) {
		t.Fatalf("err=%v, want ErrAAL5Padding", err)
	}
}

func TestAAL5RejectsMisalignment(t *testing.T) {
	for _, length := range []int{0, 1, 47, 49, 95} {
		packet := make([]byte, length)
		if _, err := DecodeAAL5(packet); !errors.Is(err, ErrAAL5Alignment) {
			t.Fatalf("length %d: err=%v", length, err)
		}
	}
}

func TestAAL5RejectsBadCRC(t *testing.T) {
	pduBytes, err := EncodeAAL5([]byte{0x01, 0x02, 0x03})
	if err != nil {
		t.Fatal(err)
	}
	pduBytes[0] ^= 0xFF
	if _, err := DecodeAAL5(pduBytes); !errors.Is(err, ErrAAL5CRC) {
		t.Fatalf("err=%v, want ErrAAL5CRC", err)
	}
	if _, err := DecodeAAL5WithOptions(pduBytes, AAL5Options{SkipCRC: true}); err != nil {
		t.Fatalf("SkipCRC: %v", err)
	}
}

func TestAAL5PacketTooLarge(t *testing.T) {
	packet := make([]byte, MaxPacketSize+48)
	if _, err := DecodeAAL5(packet); !errors.Is(err, ErrPacketTooLarge) {
		t.Fatalf("err=%v", err)
	}
}

func TestEncodeAAL5RejectsOversizedLength(t *testing.T) {
	payload := make([]byte, 0x10000)
	if _, err := EncodeAAL5(payload); !errors.Is(err, ErrAAL5TooLong) {
		t.Fatalf("err=%v", err)
	}
}

func fixAAL5CRC(pdu []byte) {
	binary.BigEndian.PutUint32(pdu[len(pdu)-4:], crc32.ChecksumIEEE(pdu[:len(pdu)-4]))
}
