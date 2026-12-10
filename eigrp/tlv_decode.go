package eigrp

func decodeParameters(body []byte) (*ParametersTLV, error) {
	// Classic layout requires 22 body octets; the RFC 7868 layout is 26.
	if len(body) < 22 {
		return nil, ErrTLVTruncated
	}
	t := &ParametersTLV{
		IOSMajorVersion:   body[0],
		IOSMinorVersion:   body[1],
		EIGRPMajorVersion: body[2],
		EIGRPMinorVersion: body[3],
		NextMulticastSeq:  u32(body[4:8]),
		Reserved:          u32(body[8:12]),
		K1:                body[12],
		K2:                body[13],
		K3:                body[14],
		K4:                body[15],
		K5:                body[16],
		K6:                body[17],
		HoldTime:          u16(body[18:20]),
		HelloInterval:     u16(body[20:22]),
	}
	if len(body) >= 26 {
		topo := u32(body[22:26])
		t.TopologyID = &topo
		if len(body) > 26 {
			t.Pad = clone(body[26:])
		}
	} else if len(body) > 22 {
		// Partial/non-standard extension: retain rather than reject.
		t.Pad = clone(body[22:])
	}
	return t, nil
}

func decodeSoftwareVersion(body []byte) (*SoftwareVersionTLV, error) {
	if len(body) < 5 {
		return nil, ErrTLVTruncated
	}
	t := &SoftwareVersionTLV{
		IOSMajorVersion:   body[0],
		IOSMinorVersion:   body[1],
		EIGRPMajorVersion: body[2],
		EIGRPMinorVersion: body[3],
		Reserved1:         body[4],
	}
	if len(body) > 5 {
		t.Pad = clone(body[5:])
	}
	return t, nil
}

func decodeNextMulticastSeq(body []byte) (*NextMulticastSeqTLV, error) {
	if len(body) < 4 {
		return nil, ErrTLVTruncated
	}
	t := &NextMulticastSeqTLV{NextMulticastSeq: u32(body[0:4])}
	if len(body) > 4 {
		t.Pad = clone(body[4:])
	}
	return t, nil
}

// decodeRoute parses every route TLV family. addrBits is 32 or 128 and
// external selects the External Metrics block layout.
func decodeRoute(body []byte, addrBits uint8, external bool) (TLV, error) {
	nhLen := 4
	if addrBits == ipv6Bits {
		nhLen = 16
	}

	// Fixed-size body fields: next-hop + originating router(4) +
	// AS/FD/RD(12). The reserved and prefix-length octets (2) are walked
	// explicitly below, after which p points at the destination prefix.
	// External routes additionally require the 20-octet legacy block.
	fixed := nhLen + 4 + 12 + 2
	if external {
		fixed += 20
	}
	if len(body) < fixed {
		return nil, ErrTLVTruncated
	}

	p := 0
	m := RouteMetrics{}
	copy(m.NextHop[:nhLen], body[p:p+nhLen])
	p += nhLen
	copy(m.OriginatingRouter[:4], body[p:p+4])
	p += 4
	m.ASNumber = u32(body[p : p+4])
	p += 4
	m.FeasibleDistance = u32(body[p : p+4])
	p += 4
	m.ReportedDistance = u32(body[p : p+4])
	p += 4
	p++ // reserved destination flags octet
	m.PrefixLen = body[p]
	p++

	if m.PrefixLen > addrBits {
		return nil, ErrPrefixLength
	}
	prefixBytes := ceilBits(m.PrefixLen)
	if len(body)-p < prefixBytes {
		return nil, ErrTLVTruncated
	}

	ext := ExternalMetrics{}
	if external {
		tail := body[p+prefixBytes:]
		switch len(tail) {
		case 20, 24:
		default:
			return nil, ErrMalformedTLV
		}
		ext = decodeExternalMetrics(tail)
	} else if len(body) != fixed+prefixBytes {
		return nil, ErrMalformedTLV
	}

	m.DestPrefix = clone(body[p : p+prefixBytes])

	if addrBits == ipv4Bits {
		if external {
			return &IPv4ExternalRoute{RouteMetrics: m, ExternalMetrics: ext}, nil
		}
		return &IPv4InternalRoute{RouteMetrics: m}, nil
	}
	if external {
		return &IPv6ExternalRoute{RouteMetrics: m, ExternalMetrics: ext}, nil
	}
	return &IPv6InternalRoute{RouteMetrics: m}, nil
}

func decodeExternalMetrics(b []byte) ExternalMetrics {
	e := ExternalMetrics{
		RouterID:         u32(b[0:4]),
		ExternalAS:       u32(b[4:8]),
		ExternalTag:      u32(b[8:12]),
		ExternalMetric:   u32(b[12:16]),
		Reserved1:        b[16],
		Reserved2:        b[17],
		ExternalProtocol: b[18],
		Flags:            b[19],
	}
	if len(b) == 24 {
		e.HasAttributeID = true
		e.ExternalAttributeID = u32(b[20:24])
	}
	return e
}
