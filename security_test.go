package ospfv3

import (
	"bytes"
	"encoding/binary"
	"errors"
	"testing"
)

func flipLSAField(t *testing.T, raw []byte, off int, value uint16) []byte {
	t.Helper()
	b := append([]byte(nil), raw...)
	binary.BigEndian.PutUint16(b[off:off+2], value)
	return sealLSA(t, b)
}

func TestRejectsBadPacketLength(t *testing.T) {
	raw := mustMarshalPacket(t, helloPacketTest())

	b := append([]byte(nil), raw...)
	binary.BigEndian.PutUint16(b[2:4], uint16(len(b)+4))
	if _, err := DecodePacket(b); !errors.Is(err, ErrPacketLength) {
		t.Fatalf("long Packet Length: got %v, want ErrPacketLength", err)
	}

	b = append([]byte(nil), raw...)
	binary.BigEndian.PutUint16(b[2:4], uint16(len(b)-4))
	if _, err := DecodePacket(b); !errors.Is(err, ErrPacketLength) {
		t.Fatalf("short Packet Length: got %v, want ErrPacketLength", err)
	}

	withTrailer := append(append([]byte(nil), raw...), 0, 0, 0, 0)
	if _, err := DecodePacket(withTrailer); !errors.Is(err, ErrPacketLength) {
		t.Fatalf("auth-like trailer: got %v, want ErrPacketLength", err)
	}
}

func TestRejectsBadPacketChecksum(t *testing.T) {
	raw := mustMarshalPacket(t, lsuPacketTest(t))
	raw[12] ^= 0x80
	if _, err := DecodePacket(raw); !errors.Is(err, ErrChecksum) {
		t.Fatalf("got %v, want ErrChecksum", err)
	}
}

func TestRejectsLSAHeaderSmallerThanTwenty(t *testing.T) {
	raw := mustMarshalLSA(t, routerLSATest(t))
	b := append([]byte(nil), raw...)
	binary.BigEndian.PutUint16(b[18:20], 19)
	if _, err := DecodeLSA(b); !errors.Is(err, ErrLSALength) {
		t.Fatalf("got %v, want ErrLSALength", err)
	}

	hdr := append([]byte(nil), raw...)
	binary.BigEndian.PutUint16(hdr[18:20], 0)
	if _, err := DecodeLSAHeader(hdr); !errors.Is(err, ErrLSALength) {
		t.Fatalf("header-only length: got %v, want ErrLSALength", err)
	}
}

func TestRejectsBadAge(t *testing.T) {
	raw := mustMarshalLSA(t, routerLSATest(t))
	bad := flipLSAField(t, raw, 0, MaxAge+1)
	if _, err := DecodeLSA(bad); !errors.Is(err, ErrAge) {
		t.Fatalf("age %d: got %v, want ErrAge", MaxAge+1, err)
	}

	doNotAge := flipLSAField(t, raw, 0, 0x8000)
	if err := ValidateLSA(doNotAge); err != nil {
		t.Fatalf("DoNotAge LSA should validate: %v", err)
	}

	doNotAgeTooOld := flipLSAField(t, raw, 0, 0x8000|(MaxAge+1))
	if _, err := DecodeLSA(doNotAgeTooOld); !errors.Is(err, ErrAge) {
		t.Fatalf("DoNotAge with excessive seconds: got %v, want ErrAge", err)
	}
}

func TestRejectsForgedFletcherChecksum(t *testing.T) {
	raw := mustMarshalLSA(t, intraAreaPrefixLSATest(t))
	for _, delta := range []byte{1, 0x80, 0xff} {
		b := append([]byte(nil), raw...)
		b[16] ^= delta
		if _, err := DecodeLSA(b); !errors.Is(err, ErrChecksum) {
			t.Fatalf("checksum delta %#x: got %v, want ErrChecksum", delta, err)
		}
	}
}

func TestRejectsLSAInLSUWithBadLength(t *testing.T) {
	p := lsuPacketTest(t)
	raw := mustMarshalPacket(t, p)
	// First LSA starts at packet offset 16 + 4. Increase its length so it
	// runs past the packet body.
	b := append([]byte(nil), raw...)
	firstLSA := HeaderLen + 4
	binary.BigEndian.PutUint16(b[firstLSA+18:firstLSA+20], uint16(len(b)))
	// Recompute only the packet checksum; the LSA length is now malformed.
	b[12], b[13] = 0, 0
	binary.BigEndian.PutUint16(b[12:14], internetChecksum(b, 12))
	if _, err := DecodePacket(b); !errors.Is(err, ErrLSALength) {
		t.Fatalf("got %v, want ErrLSALength", err)
	}
}

func TestRejectsLSUCountMismatch(t *testing.T) {
	p := lsuPacketTest(t)
	raw := mustMarshalPacket(t, p)
	b := append([]byte(nil), raw...)
	binary.BigEndian.PutUint32(b[HeaderLen:HeaderLen+4], 0xffffffff)
	b[12], b[13] = 0, 0
	binary.BigEndian.PutUint16(b[12:14], internetChecksum(b, 12))
	if _, err := DecodePacket(b); !errors.Is(err, ErrLSACount) {
		t.Fatalf("got %v, want ErrLSACount", err)
	}

	b = append([]byte(nil), raw...)
	binary.BigEndian.PutUint32(b[HeaderLen:HeaderLen+4], 0)
	b[12], b[13] = 0, 0
	binary.BigEndian.PutUint16(b[12:14], internetChecksum(b, 12))
	if _, err := DecodePacket(b); !errors.Is(err, ErrTrailingData) {
		t.Fatalf("zero count with LSAs: got %v, want ErrTrailingData", err)
	}
}

func rawLSABody(t *testing.T, typ LSAType, body []byte) []byte {
	t.Helper()
	h := LSAHeader{
		Age:         1,
		Type:        typ,
		LinkStateID: 1,
		Length:      uint16(LSAHeaderLen + len(body)),
	}
	b := make([]byte, LSAHeaderLen, LSAHeaderLen+len(body))
	if _, err := h.MarshalTo(b); err != nil {
		t.Fatal(err)
	}
	b = append(b, body...)
	return sealLSA(t, b)
}

func TestRejectsPrefixLengthAbove128(t *testing.T) {
	body := []byte{
		0, 1, 0, 0, // count = 1, reserved
		129, 0, 0, 0, // prefix length 129
	}
	raw := rawLSABody(t, LSATypeIntraAreaPrefix, body)
	if _, err := DecodeLSA(raw); !errors.Is(err, ErrPrefixLength) {
		t.Fatalf("got %v, want ErrPrefixLength", err)
	}
}

func TestRejectsPrefixAlignmentMismatch(t *testing.T) {
	body := []byte{
		0, 1, 0, 0, // count = 1, reserved
		64, 0, 0, 0, // /64 needs eight address bytes
	}
	raw := rawLSABody(t, LSATypeIntraAreaPrefix, body)
	if _, err := DecodeLSA(raw); !errors.Is(err, ErrPrefixAlign) {
		t.Fatalf("got %v, want ErrPrefixAlign", err)
	}
}

func TestRejectsNonZeroPrefixPaddingAndBits(t *testing.T) {
	body := []byte{
		0, 1, 0, 0,
		20, 0, 0, 0,
		0x20, 0x01, 0x11, 0x01, // low four address bits set + non-zero pad
	}
	raw := rawLSABody(t, LSATypeIntraAreaPrefix, body)
	if _, err := DecodeLSA(raw); !errors.Is(err, ErrPrefixLength) {
		t.Fatalf("non-zero prefix bits: got %v, want ErrPrefixLength", err)
	}

	body[6] = 0x10
	body[7] = 0x01
	raw = rawLSABody(t, LSATypeIntraAreaPrefix, body)
	if _, err := DecodeLSA(raw); !errors.Is(err, ErrReserved) {
		t.Fatalf("non-zero padding: got %v, want ErrReserved", err)
	}
}

func TestRejectsReservedFields(t *testing.T) {
	raw := mustMarshalLSA(t, networkLSATest(t))
	b := append([]byte(nil), raw...)
	b[20] = 1
	sealLSA(t, b)
	if _, err := DecodeLSA(b); !errors.Is(err, ErrReserved) {
		t.Fatalf("network reserved: got %v, want ErrReserved", err)
	}
}

func TestUnknownLSAPassthrough(t *testing.T) {
	want := unknownLSATest(t).Unknown.Payload
	raw := mustMarshalLSA(t, unknownLSATest(t))
	got, err := DecodeLSA(raw)
	if err != nil {
		t.Fatal(err)
	}
	if got.Header.Type != LSAType(0xa0ff) {
		t.Fatalf("type not preserved: %v", got.Header.Type)
	}
	if !bytes.Equal(got.Unknown.Payload, want) {
		t.Fatalf("payload not preserved: got %x want %x", got.Unknown.Payload, want)
	}
	out, err := got.Marshal()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(out, raw) {
		t.Fatalf("unknown LSA did not round-trip:\n got %x\nwant %x", out, raw)
	}
}
