package eigrp

func (r *IPv4InternalRoute) marshalTo(dst []byte) ([]byte, error) {
	body, err := appendRouteBody(nil, r.RouteMetrics, ipv4Bits, nil)
	if err != nil {
		return nil, err
	}
	return appendTLV(dst, TLVIPv4InternalRoutes, body)
}

func (r *IPv4ExternalRoute) marshalTo(dst []byte) ([]byte, error) {
	body, err := appendRouteBody(nil, r.RouteMetrics, ipv4Bits, &r.ExternalMetrics)
	if err != nil {
		return nil, err
	}
	return appendTLV(dst, TLVIPv4ExternalRoutes, body)
}

func (r *IPv6InternalRoute) marshalTo(dst []byte) ([]byte, error) {
	body, err := appendRouteBody(nil, r.RouteMetrics, ipv6Bits, nil)
	if err != nil {
		return nil, err
	}
	return appendTLV(dst, TLVIPv6InternalRoutes, body)
}

func (r *IPv6ExternalRoute) marshalTo(dst []byte) ([]byte, error) {
	body, err := appendRouteBody(nil, r.RouteMetrics, ipv6Bits, &r.ExternalMetrics)
	if err != nil {
		return nil, err
	}
	return appendTLV(dst, TLVIPv6ExternalRoutes, body)
}

// appendRouteBody builds the shared route TLV body: metrics, destination
// prefix and, for external routes, the External Metrics block.
func appendRouteBody(dst []byte, m RouteMetrics, addrBits uint8, ext *ExternalMetrics) ([]byte, error) {
	if m.PrefixLen > addrBits {
		return nil, ErrPrefixLength
	}
	nhLen := 4
	if addrBits == ipv6Bits {
		nhLen = 16
	}
	prefixBytes := ceilBits(m.PrefixLen)
	if len(m.DestPrefix) != prefixBytes {
		return nil, ErrMalformedTLV
	}

	body := dst
	body = append(body, m.NextHop[:nhLen]...)
	body = append(body, m.OriginatingRouter[:4]...)
	body = appendBe32(body, m.ASNumber)
	body = appendBe32(body, m.FeasibleDistance)
	body = appendBe32(body, m.ReportedDistance)
	body = append(body, 0) // reserved destination flags
	body = append(body, m.PrefixLen)
	body = append(body, m.DestPrefix...)

	if ext != nil {
		body = appendBe32(body, ext.RouterID)
		body = appendBe32(body, ext.ExternalAS)
		body = appendBe32(body, ext.ExternalTag)
		body = appendBe32(body, ext.ExternalMetric)
		body = append(body,
			ext.Reserved1, ext.Reserved2,
			ext.ExternalProtocol, ext.Flags)
		if ext.HasAttributeID {
			body = appendBe32(body, ext.ExternalAttributeID)
		}
	}

	// Guard against exceeding the 16-bit TLV length field.
	if len(body)-len(dst)+4 > 0xffff {
		return nil, ErrTLVTooLarge
	}
	return body, nil
}
