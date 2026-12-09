package pcep

import (
	"encoding/binary"
	"net"
)

// Route is an ordered list of ERO, IRO or RRO subobjects.
type Route struct {
	Subobjects []Subobject
}

// Subobject is one variable-length RSVP-TE-style route subobject.
type Subobject struct {
	Loose        bool
	Type         uint8
	Length       int
	Raw          []byte
	PrefixLength uint8
	IPv4         net.IP
	IPv6         net.IP
	ASNumber     uint16
	InterfaceID  uint32
}

// DecodeRoute strictly walks route subobjects inside an ERO/IRO/RRO body.
// Each Length is an absolute stride and may never cross the containing object.
func DecodeRoute(body []byte) (*Route, error) {
	route := &Route{Subobjects: make([]Subobject, 0, 4)}
	pos := 0
	for pos < len(body) {
		if len(body)-pos < 2 {
			return nil, lengthError(CodeShortSubobjectHeader, pos, "subobject-header", 2, len(body)-pos, "route subobject needs type and length")
		}

		first := body[pos]
		length := int(body[pos+1])
		if length < 2 {
			return nil, lengthError(CodeSubobjectLengthTooSmall, pos+1, "subobject-length", 2, length, "subobject length includes type and length bytes")
		}
		end := pos + length
		if end > len(body) {
			return nil, lengthError(CodeSubobjectExceedsObject, pos+1, "subobject-length", len(body)-pos, length, "subobject extends beyond route object")
		}
		if length&3 != 0 {
			return nil, lengthError(CodeSubobjectLengthAlignment, pos+1, "subobject-length", align4(length), length, "route subobject length must be four-byte aligned")
		}

		raw := body[pos:end]
		subobject := Subobject{
			Loose:  first&routeLooseMask != 0,
			Type:   first & routeTypeMask,
			Length: length,
			Raw:    raw,
		}
		if err := decodeSubobjectValue(&subobject); err != nil {
			return nil, err
		}
		route.Subobjects = append(route.Subobjects, subobject)
		pos = end
	}
	return route, nil
}

func decodeSubobjectValue(subobject *Subobject) error {
	raw := subobject.Raw
	switch subobject.Type {
	case RouteSubobjectIPv4Prefix:
		if subobject.Length != 8 || len(raw) < 8 {
			return lengthError(CodeInvalidSubobject, -1, "ero-ipv4", 8, subobject.Length, "IPv4 prefix subobject must be eight bytes")
		}
		subobject.PrefixLength = raw[2]
		if subobject.PrefixLength > 32 {
			return lengthError(CodeInvalidSubobject, -1, "prefix-length", 32, int(subobject.PrefixLength), "IPv4 prefix length exceeds 32")
		}
		subobject.IPv4 = net.IP(raw[4:8])
	case RouteSubobjectIPv6Prefix:
		if subobject.Length != 20 || len(raw) < 20 {
			return lengthError(CodeInvalidSubobject, -1, "ero-ipv6", 20, subobject.Length, "IPv6 prefix subobject must be twenty bytes")
		}
		subobject.PrefixLength = raw[2]
		if subobject.PrefixLength > 128 {
			return lengthError(CodeInvalidSubobject, -1, "prefix-length", 128, int(subobject.PrefixLength), "IPv6 prefix length exceeds 128")
		}
		subobject.IPv6 = net.IP(raw[4:20])
	case RouteSubobjectUnnumberedID:
		if subobject.Length != 8 || len(raw) < 8 {
			return lengthError(CodeInvalidSubobject, -1, "ero-unnumbered", 8, subobject.Length, "unnumbered interface subobject must be eight bytes")
		}
		subobject.InterfaceID = binary.BigEndian.Uint32(raw[4:8])
	case RouteSubobjectASNumber:
		if subobject.Length != 4 || len(raw) < 4 {
			return lengthError(CodeInvalidSubobject, -1, "ero-as", 4, subobject.Length, "AS number subobject must be four bytes")
		}
		subobject.ASNumber = binary.BigEndian.Uint16(raw[2:4])
	}
	return nil
}

// MarshalBody concatenates the encoded subobjects.
func (r *Route) MarshalBody() ([]byte, error) {
	if r == nil {
		return nil, protocolError(CodeInvalidSubobject, -1, "route", "nil route object")
	}
	var body []byte
	for i := range r.Subobjects {
		subobject := &r.Subobjects[i]
		raw := subobject.Raw
		if len(raw) == 0 {
			raw = encodeSubobject(subobject)
		}
		if len(raw) < 2 || int(raw[1]) != len(raw) {
			return nil, protocolError(CodeInvalidSubobject, -1, "subobject-length", "encoded subobject length is inconsistent")
		}
		body = append(body, raw...)
	}
	return body, nil
}

// MarshalObject wraps the route list in an ERO object.
func (r *Route) MarshalERO() ([]byte, error) {
	body, err := r.MarshalBody()
	if err != nil {
		return nil, err
	}
	return wrapObject(ClassERO, ObjectTypeRoute, false, false, body)
}

func encodeSubobject(subobject *Subobject) []byte {
	switch subobject.Type {
	case RouteSubobjectIPv4Prefix:
		raw := make([]byte, 8)
		if subobject.Loose {
			raw[0] = routeLooseMask
		}
		raw[0] |= RouteSubobjectIPv4Prefix
		raw[1] = 8
		raw[2] = subobject.PrefixLength
		if subobject.IPv4 != nil {
			copy(raw[4:8], subobject.IPv4.To4())
		}
		return raw
	case RouteSubobjectIPv6Prefix:
		raw := make([]byte, 20)
		if subobject.Loose {
			raw[0] = routeLooseMask
		}
		raw[0] |= RouteSubobjectIPv6Prefix
		raw[1] = 20
		raw[2] = subobject.PrefixLength
		if subobject.IPv6 != nil {
			copy(raw[4:20], subobject.IPv6.To16())
		}
		return raw
	case RouteSubobjectUnnumberedID:
		raw := make([]byte, 8)
		if subobject.Loose {
			raw[0] = routeLooseMask
		}
		raw[0] |= RouteSubobjectUnnumberedID
		raw[1] = 8
		binary.BigEndian.PutUint32(raw[4:8], subobject.InterfaceID)
		return raw
	case RouteSubobjectASNumber:
		raw := make([]byte, 4)
		if subobject.Loose {
			raw[0] = routeLooseMask
		}
		raw[0] |= RouteSubobjectASNumber
		raw[1] = 4
		binary.BigEndian.PutUint16(raw[2:4], subobject.ASNumber)
		return raw
	default:
		length := align4(2 + len(subobject.Raw))
		raw := make([]byte, length)
		if subobject.Loose {
			raw[0] = routeLooseMask
		}
		raw[0] |= subobject.Type & routeTypeMask
		raw[1] = byte(length)
		copy(raw[2:], subobject.Raw)
		return raw
	}
}

// NewIPv4Subobject builds a strict/loose IPv4-prefix ERO subobject.
func NewIPv4Subobject(loose bool, address net.IP, prefixLength uint8) (Subobject, error) {
	ipv4 := address.To4()
	if ipv4 == nil {
		return Subobject{}, protocolError(CodeInvalidSubobject, -1, "ipv4", "address is not IPv4")
	}
	if prefixLength > 32 {
		return Subobject{}, lengthError(CodeInvalidSubobject, -1, "prefix-length", 32, int(prefixLength), "IPv4 prefix length exceeds 32")
	}
	subobject := Subobject{Loose: loose, Type: RouteSubobjectIPv4Prefix, PrefixLength: prefixLength, IPv4: net.IP(append([]byte(nil), ipv4...))}
	subobject.Raw = encodeSubobject(&subobject)
	subobject.Length = len(subobject.Raw)
	return subobject, nil
}

// NewASNumberSubobject builds a two-byte AS-number ERO subobject.
func NewASNumberSubobject(loose bool, asNumber uint16) Subobject {
	subobject := Subobject{Loose: loose, Type: RouteSubobjectASNumber, ASNumber: asNumber}
	subobject.Raw = encodeSubobject(&subobject)
	subobject.Length = len(subobject.Raw)
	return subobject
}

// NewUnnumberedInterfaceSubobject builds an unnumbered interface ID subobject.
func NewUnnumberedInterfaceSubobject(loose bool, interfaceID uint32) Subobject {
	subobject := Subobject{Loose: loose, Type: RouteSubobjectUnnumberedID, InterfaceID: interfaceID}
	subobject.Raw = encodeSubobject(&subobject)
	subobject.Length = len(subobject.Raw)
	return subobject
}
