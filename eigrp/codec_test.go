package eigrp

import (
	"bytes"
	"errors"
	"testing"
)

func TestDecodeRoundTripAllFamilies(t *testing.T) {
	frames := validStream()
	for i, frame := range frames {
		pkt, err := Unmarshal(frame)
		if err != nil {
			t.Fatalf("frame %d: unexpected decode error: %v", i, err)
		}
		if pkt.Header.Version != 2 {
			t.Fatalf("frame %d: bad version", i)
		}
		if len(pkt.TLV) != 1 {
			t.Fatalf("frame %d: want 1 tlv, got %d", i, len(pkt.TLV))
		}
		out, err := pkt.Marshal()
		if err != nil {
			t.Fatalf("frame %d: marshal: %v", i, err)
		}
		if !bytes.Equal(out, frame) {
			t.Fatalf("frame %d: round trip mismatch\nwant %x\n got %x", i, frame, out)
		}
	}
}

func TestChecksumFieldRecomputed(t *testing.T) {
	frame := validIPv4InternalFrame(1)
	pkt, err := Unmarshal(frame)
	if err != nil {
		t.Fatal(err)
	}
	// Corrupt the stored checksum; Marshal must overwrite it correctly.
	pkt.Header.Checksum = 0xffff
	out, err := pkt.Marshal()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(out, frame) {
		t.Fatal("marshaled frame did not restore the correct checksum")
	}
}

func TestInvalidVersionAndOpcode(t *testing.T) {
	frame := validParametersFrame(1)

	bad := bytes.Clone(frame)
	bad[0] = 3
	if _, err := Unmarshal(bad); !errors.Is(err, ErrInvalidVersion) {
		t.Fatalf("version: want ErrInvalidVersion, got %v", err)
	}

	for _, opcode := range []uint8{0, 7, 10, 11, 255} {
		bad = bytes.Clone(frame)
		bad[1] = opcode
		if _, err := Unmarshal(bad); !errors.Is(err, ErrInvalidOpcode) {
			t.Fatalf("opcode %d: want ErrInvalidOpcode, got %v", opcode, err)
		}
	}

	for _, opcode := range []uint8{1, 2, 3, 4, 5, 6, 8, 9} {
		if !ValidOpcode(opcode) {
			t.Fatalf("opcode %d should be valid", opcode)
		}
	}
}

func TestChecksumMismatchRejected(t *testing.T) {
	frame := validParametersFrame(1)
	frame[HeaderLen+5] ^= 0xff // flip a TLV body bit
	if _, err := Unmarshal(frame); !errors.Is(err, ErrChecksum) {
		t.Fatalf("want ErrChecksum, got %v", err)
	}

	frame = validParametersFrame(1)
	frame[2] ^= 0xff // corrupt checksum itself
	if _, err := Unmarshal(frame); !errors.Is(err, ErrChecksum) {
		t.Fatalf("corrupt checksum: want ErrChecksum, got %v", err)
	}
}

func TestTruncatedHeaderAndBodyNoPanic(t *testing.T) {
	frame := validIPv4InternalFrame(1)
	for n := 0; n < len(frame); n++ {
		if _, err := Unmarshal(frame[:n]); err == nil {
			t.Fatalf("prefix %d: expected rejection of truncated frame", n)
		}
	}
}

func TestTLVLengthUnderFourRejected(t *testing.T) {
	frame := validParametersFrame(1)
	binaryPutU16(frame[HeaderLen+2:HeaderLen+4], 3)
	if _, err := Unmarshal(frame); !errors.Is(err, ErrTLVTooShort) {
		t.Fatalf("want ErrTLVTooShort, got %v", err)
	}
}

func TestTLVOverflowRejected(t *testing.T) {
	frame := validParametersFrame(1)
	// Claim a TLV longer than the whole frame.
	binaryPutU16(frame[HeaderLen+2:HeaderLen+4], uint16(len(frame)+10))
	if _, err := Unmarshal(frame); !errors.Is(err, ErrTLVOverflow) {
		t.Fatalf("want ErrTLVOverflow, got %v", err)
	}
}

func TestRouteTLVTruncationRejected(t *testing.T) {
	frame := validIPv4InternalFrame(1)
	// Trim one byte off the route TLV while shrinking its length field.
	total := len(frame)
	shrunk := bytes.Clone(frame[:total-1])
	binaryPutU16(shrunk[HeaderLen+2:HeaderLen+4],
		uint16(len(shrunk)-HeaderLen))
	if _, err := Unmarshal(shrunk); err == nil {
		t.Fatal("expected truncated route TLV to be rejected")
	}
}

func TestPrefixLengthOverLimitRejected(t *testing.T) {
	// IPv4 internal route: prefix length byte sits right before the prefix.
	frame := validIPv4InternalFrame(1)
	// Frame offset: 20 hdr + 4 tlv + (4+4+4+4+4 metrics + 1 reserved) = 45.
	frame[45] = 33
	frame = withChecksum(frame)
	if _, err := Unmarshal(frame); !errors.Is(err, ErrPrefixLength) {
		t.Fatalf("ipv4: want ErrPrefixLength, got %v", err)
	}

	v6 := validIPv6InternalFrame(1)
	// IPv6: nh16+or4+12 metrics+reserved = 33 body index, +24 framing = 57.
	v6[57] = 129
	v6 = withChecksum(v6)
	if _, err := Unmarshal(v6); !errors.Is(err, ErrPrefixLength) {
		t.Fatalf("ipv6: want ErrPrefixLength, got %v", err)
	}
}

func TestExternalBlockSizeStrict(t *testing.T) {
	frame := validIPv4ExternalFrame(1)
	// Reduce the 24-byte external block to an illegal 16 bytes by cutting
	// eight bytes and rewriting the TLV length.
	cut := len(frame) - 8
	shrunk := bytes.Clone(frame[:cut])
	binaryPutU16(shrunk[HeaderLen+2:HeaderLen+4],
		uint16(len(shrunk)-HeaderLen))
	if _, err := Unmarshal(shrunk); !errors.Is(err, ErrMalformedTLV) {
		t.Fatalf("want ErrMalformedTLV, got %v", err)
	}
}

func TestUnknownTLVPreserved(t *testing.T) {
	body := []byte{0xde, 0xad, 0xbe, 0xef, 0x00, 0x01}
	frame := rawHeader(2, OpcodeHello, 0, 1, 0, 1)
	frame = append(frame, rawTLV(0x1234, body)...)
	frame = withChecksum(frame)

	pkt, err := Unmarshal(frame)
	if err != nil {
		t.Fatal(err)
	}
	raw, ok := pkt.TLV[0].(*RawTLV)
	if !ok {
		t.Fatalf("want *RawTLV, got %T", pkt.TLV[0])
	}
	if raw.Type() != 0x1234 || !bytes.Equal(raw.Body, body) {
		t.Fatal("raw tlv body mismatch")
	}
	out, err := pkt.Marshal()
	if err != nil || !bytes.Equal(out, frame) {
		t.Fatalf("raw tlv round trip failed: %v", err)
	}
}

func TestParametersTopologyIDLayout(t *testing.T) {
	body := make([]byte, 26)
	body[12], body[14] = 1, 1
	binaryPutU32(body[22:26], 555)
	frame := rawHeader(2, OpcodeHello, 0, 1, 0, 1)
	frame = append(frame, rawTLV(TLVParameters, body)...)
	frame = withChecksum(frame)

	pkt, err := Unmarshal(frame)
	if err != nil {
		t.Fatal(err)
	}
	params := pkt.TLV[0].(*ParametersTLV)
	if params.TopologyID == nil || *params.TopologyID != 555 {
		t.Fatalf("topology id not decoded: %+v", params)
	}
	out, err := pkt.Marshal()
	if err != nil || !bytes.Equal(out, frame) {
		t.Fatalf("topology layout round trip failed: %v", err)
	}
}

func TestMarshalRejectsBadHeader(t *testing.T) {
	pkt := &Packet{Header: Header{Version: 1, Opcode: OpcodeHello}}
	if _, err := pkt.Marshal(); !errors.Is(err, ErrInvalidVersion) {
		t.Fatalf("want ErrInvalidVersion, got %v", err)
	}
	pkt.Header.Version = 2
	pkt.Header.Opcode = 7
	if _, err := pkt.Marshal(); !errors.Is(err, ErrInvalidOpcode) {
		t.Fatalf("want ErrInvalidOpcode, got %v", err)
	}
}

func binaryPutU16(b []byte, v uint16) {
	b[0] = byte(v >> 8)
	b[1] = byte(v)
}

func binaryPutU32(b []byte, v uint32) {
	b[0] = byte(v >> 24)
	b[1] = byte(v >> 16)
	b[2] = byte(v >> 8)
	b[3] = byte(v)
}
