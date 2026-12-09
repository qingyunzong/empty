package pcep

import "net"

// RequestConfig is the high-level configuration for a valid RFC 5440 PCReq.
type RequestConfig struct {
	RequestID             uint32
	Source                net.IP
	Destination           net.IP
	SetupPriority         uint8
	HoldingPriority       uint8
	ExcludeAny            uint32
	IncludeAny            uint32
	IncludeAll            uint32
	LocalProtection       bool
	ProtectionEnforcement bool
	ERO                   []Subobject
	IncludeLSPA           bool
}

// EncodePCReq builds a strictly aligned PCReq containing RP, END-POINTS,
// optional LSPA and optional ERO.
func EncodePCReq(config RequestConfig) ([]byte, error) {
	if config.RequestID == 0 {
		return nil, protocolError(CodeInvalidRequestID, -1, "rp-id", "RP-ID zero is reserved and invalid")
	}
	if config.SetupPriority > 7 || config.HoldingPriority > 7 {
		return nil, lengthError(CodeInvalidPriority, -1, "priority", 7, int(config.SetupPriority), "priorities must be in 0..7")
	}

	rp := &RP{RequestID: config.RequestID}
	rpObject, err := rp.MarshalObject()
	if err != nil {
		return nil, err
	}

	endpoints := &Endpoints{Source: config.Source, Destination: config.Destination}
	endpointObject, err := endpoints.MarshalObject()
	if err != nil {
		return nil, err
	}

	objects := [][]byte{rpObject, endpointObject}

	if config.IncludeLSPA {
		lspa := &LSPA{
			ExcludeAny:            config.ExcludeAny,
			IncludeAny:            config.IncludeAny,
			IncludeAll:            config.IncludeAll,
			SetupPriority:         config.SetupPriority,
			HoldingPriority:       config.HoldingPriority,
			LocalProtection:       config.LocalProtection,
			ProtectionEnforcement: config.ProtectionEnforcement,
		}
		lspaObject, err := lspa.MarshalObject()
		if err != nil {
			return nil, err
		}
		objects = append(objects, lspaObject)
	}

	if len(config.ERO) > 0 {
		route := &Route{Subobjects: config.ERO}
		eroObject, err := route.MarshalERO()
		if err != nil {
			return nil, err
		}
		objects = append(objects, eroObject)
	}

	return EncodeMessage(MessagePCReq, objects...)
}

// ValidPathRequestFixture returns a deterministic IPv4 PCReq used by tests and
// benchmarks. It contains RP, END-POINTS, LSPA and two ERO hops.
func ValidPathRequestFixture(requestID uint32) ([]byte, error) {
	firstHop, err := NewIPv4Subobject(false, net.ParseIP("192.0.2.1"), 32)
	if err != nil {
		return nil, err
	}
	secondHop, err := NewIPv4Subobject(true, net.ParseIP("198.51.100.2"), 32)
	if err != nil {
		return nil, err
	}
	return EncodePCReq(RequestConfig{
		RequestID:       requestID,
		Source:          net.ParseIP("203.0.113.10"),
		Destination:     net.ParseIP("203.0.113.20"),
		SetupPriority:   7,
		HoldingPriority: 0,
		IncludeLSPA:     true,
		LocalProtection: true,
		ERO:             []Subobject{firstHop, secondHop},
	})
}
