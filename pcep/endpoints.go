package pcep

import "net"

// Endpoints is the RFC 5440 END-POINTS object (class 4).
type Endpoints struct {
	ObjectType  uint8
	Source      net.IP
	Destination net.IP
}

// DecodeEndpoints decodes an END-POINTS object body.
func DecodeEndpoints(objectType uint8, body []byte) (*Endpoints, error) {
	switch objectType {
	case ObjectTypeEndPointsIPv4:
		if len(body) != 8 {
			return nil, lengthError(CodeShortEndpoints, 0, "endpoints-ipv4", 8, len(body), "IPv4 endpoints contain source and destination addresses")
		}
		return &Endpoints{
			ObjectType:  objectType,
			Source:      net.IP(body[0:4]),
			Destination: net.IP(body[4:8]),
		}, nil
	case ObjectTypeEndPointsIPv6:
		if len(body) != 32 {
			return nil, lengthError(CodeShortEndpoints, 0, "endpoints-ipv6", 32, len(body), "IPv6 endpoints contain source and destination addresses")
		}
		return &Endpoints{
			ObjectType:  objectType,
			Source:      net.IP(body[0:16]),
			Destination: net.IP(body[16:32]),
		}, nil
	default:
		return nil, protocolError(CodeUnsupportedEndpointType, 1, "object-type", "unsupported END-POINTS object type")
	}
}

// MarshalObject encodes the complete END-POINTS object.
func (e *Endpoints) MarshalObject() ([]byte, error) {
	if e == nil {
		return nil, protocolError(CodeShortEndpoints, -1, "endpoints", "nil END-POINTS object")
	}

	source4 := e.Source.To4()
	destination4 := e.Destination.To4()
	if source4 != nil && destination4 != nil {
		body := make([]byte, 8)
		copy(body[0:4], source4)
		copy(body[4:8], destination4)
		return wrapObject(ClassEndPoints, ObjectTypeEndPointsIPv4, false, false, body)
	}

	source16 := e.Source.To16()
	destination16 := e.Destination.To16()
	if source16 == nil || destination16 == nil {
		return nil, protocolError(CodeUnsupportedEndpointType, -1, "endpoints", "source and destination must be IPv4 or IPv6 addresses")
	}
	body := make([]byte, 32)
	copy(body[0:16], source16)
	copy(body[16:32], destination16)
	return wrapObject(ClassEndPoints, ObjectTypeEndPointsIPv6, false, false, body)
}
