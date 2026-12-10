package eigrp

// Unmarshal validates and decodes one complete EIGRP frame. It never
// retains references to data: all variable-length fields are copied.
// A non-nil error means no Packet is returned and no route view state
// should be installed.
func Unmarshal(data []byte) (*Packet, error) {
	return parseFrame(data)
}

// parseFrame runs the full structural and checksum validation pipeline.
func parseFrame(data []byte) (*Packet, error) {
	if len(data) < HeaderLen {
		return nil, ErrShortPacket
	}
	hdr := Header{
		Version:  data[0],
		Opcode:   data[1],
		Checksum: u16(data[2:4]),
		Flags:    u16(data[4:6]),
		SeqNum:   u32(data[6:10]),
		AckNum:   u32(data[10:14]),
		ASNumber: u32(data[14:18]),
	}
	if hdr.Version != ProtocolVersion {
		return nil, ErrInvalidVersion
	}
	if !ValidOpcode(hdr.Opcode) {
		return nil, ErrInvalidOpcode
	}

	tlvs, err := parseTLVs(data[HeaderLen:])
	if err != nil {
		return nil, err
	}
	if got := checksum(data); got != hdr.Checksum {
		return nil, ErrChecksum
	}
	return &Packet{Header: hdr, TLV: tlvs}, nil
}

// parseTLVs walks the TLV region with explicit boundary arithmetic.
func parseTLVs(region []byte) ([]TLV, error) {
	var tlvs []TLV
	off := 0
	for off < len(region) {
		if len(region)-off < 4 {
			return nil, ErrTLVTruncated
		}
		tlvType := u16(region[off : off+2])
		tlvLen := int(u16(region[off+2 : off+4]))
		if tlvLen < 4 {
			return nil, ErrTLVTooShort
		}
		// tlvLen <= 65535 and off <= len(region), so this cannot overflow.
		if tlvLen > len(region)-off {
			return nil, ErrTLVOverflow
		}
		body := region[off+4 : off+tlvLen]
		tlv, err := decodeTLV(tlvType, body)
		if err != nil {
			return nil, err
		}
		tlvs = append(tlvs, tlv)
		off += tlvLen
	}
	return tlvs, nil
}

// decodeTLV dispatches a TLV body to its concrete decoder. Unknown types
// are preserved verbatim as RawTLV.
func decodeTLV(tlvType uint16, body []byte) (TLV, error) {
	switch tlvType {
	case TLVParameters:
		return decodeParameters(body)
	case TLVSoftwareVersion:
		return decodeSoftwareVersion(body)
	case TLVNextMulticastSeq:
		return decodeNextMulticastSeq(body)
	case TLVIPv4InternalRoutes:
		return decodeRoute(body, ipv4Bits, false)
	case TLVIPv4ExternalRoutes:
		return decodeRoute(body, ipv4Bits, true)
	case TLVIPv6InternalRoutes:
		return decodeRoute(body, ipv6Bits, false)
	case TLVIPv6ExternalRoutes:
		return decodeRoute(body, ipv6Bits, true)
	default:
		return &RawTLV{TLVType: tlvType, Body: clone(body)}, nil
	}
}
