package eigrp

// Marshal encodes a validated Packet, recomputing the checksum, and
// returns a freshly allocated wire slice.
func (p *Packet) Marshal() ([]byte, error) {
	return p.MarshalAppend(nil)
}

// MarshalAppend appends the wire encoding of p to dst, reusing its
// capacity, and returns the extended slice. The checksum field is always
// recomputed from the encoded frame.
func (p *Packet) MarshalAppend(dst []byte) ([]byte, error) {
	if p.Header.Version != ProtocolVersion {
		return nil, ErrInvalidVersion
	}
	if !ValidOpcode(p.Header.Opcode) {
		return nil, ErrInvalidOpcode
	}

	start := len(dst)
	dst = append(dst, make([]byte, HeaderLen)...)
	dst[start+0] = p.Header.Version
	dst[start+1] = p.Header.Opcode
	// Checksum slot [start+2:start+4] stays zero until the frame is whole.
	be16(dst[start+4:start+6], p.Header.Flags)
	be32(dst[start+6:start+10], p.Header.SeqNum)
	be32(dst[start+10:start+14], p.Header.AckNum)
	be32(dst[start+14:start+18], p.Header.ASNumber)
	// Header octets 18-19 are reserved and remain zero.

	var err error
	for _, tlv := range p.TLV {
		dst, err = tlv.marshalTo(dst)
		if err != nil {
			return nil, err
		}
	}
	frame := dst[start:]
	be16(frame[2:4], checksum(frame))
	return dst, nil
}

// appendTLV prefixes body with the four-byte TLV type/length header.
func appendTLV(dst []byte, tlvType uint16, body []byte) ([]byte, error) {
	if len(body)+4 > 0xffff {
		return nil, ErrTLVTooLarge
	}
	dst = append(dst, 0, 0, 0, 0)
	off := len(dst)
	be16(dst[off-4:off-2], tlvType)
	be16(dst[off-2:off], uint16(len(body)+4))
	dst = append(dst, body...)
	return dst, nil
}

func (t *RawTLV) marshalTo(dst []byte) ([]byte, error) {
	return appendTLV(dst, t.TLVType, t.Body)
}

func (t *ParametersTLV) marshalTo(dst []byte) ([]byte, error) {
	body := make([]byte, 0, 26+len(t.Pad))
	body = append(body,
		t.IOSMajorVersion, t.IOSMinorVersion,
		t.EIGRPMajorVersion, t.EIGRPMinorVersion)
	body = appendBe32(body, t.NextMulticastSeq)
	body = appendBe32(body, t.Reserved)
	body = append(body, t.K1, t.K2, t.K3, t.K4, t.K5, t.K6)
	body = appendBe16(body, t.HoldTime)
	body = appendBe16(body, t.HelloInterval)
	if t.TopologyID != nil {
		body = appendBe32(body, *t.TopologyID)
	}
	body = append(body, t.Pad...)
	return appendTLV(dst, TLVParameters, body)
}

func (t *SoftwareVersionTLV) marshalTo(dst []byte) ([]byte, error) {
	body := make([]byte, 0, 5+len(t.Pad))
	body = append(body,
		t.IOSMajorVersion, t.IOSMinorVersion,
		t.EIGRPMajorVersion, t.EIGRPMinorVersion, t.Reserved1)
	body = append(body, t.Pad...)
	return appendTLV(dst, TLVSoftwareVersion, body)
}

func (t *NextMulticastSeqTLV) marshalTo(dst []byte) ([]byte, error) {
	body := make([]byte, 0, 4+len(t.Pad))
	body = appendBe32(body, t.NextMulticastSeq)
	body = append(body, t.Pad...)
	return appendTLV(dst, TLVNextMulticastSeq, body)
}

func appendBe16(dst []byte, v uint16) []byte {
	return append(dst, byte(v>>8), byte(v))
}

func appendBe32(dst []byte, v uint32) []byte {
	return append(dst,
		byte(v>>24), byte(v>>16), byte(v>>8), byte(v))
}
