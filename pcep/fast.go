package pcep

import "encoding/binary"

// PathHop is a compact decoded ERO subobject value suitable for high-throughput
// gateways. Address arrays are copied into the result instead of retaining
// slices into the input.
type PathHop struct {
	Loose        bool
	Type         uint8
	Length       int
	PrefixLength uint8
	IPv4         [4]byte
	IPv6         [16]byte
	ASNumber     uint16
	InterfaceID  uint32
}

// PathMessage is a compact decoded view of a path-computation request. It can
// be reused with DecodePathMessage to avoid per-message heap allocation in a
// single goroutine.
type PathMessage struct {
	Header          Header
	Raw             []byte
	ObjectCount     int
	RPRequestID     uint32
	RPFlags         uint16
	EndpointType    uint8
	SourceIPv4      [4]byte
	DestinationIPv4 [4]byte
	SourceIPv6      [16]byte
	DestinationIPv6 [16]byte
	HasLSPA         bool
	ExcludeAny      uint32
	IncludeAny      uint32
	IncludeAll      uint32
	SetupPriority   uint8
	HoldingPriority uint8
	LSPAFlags       uint8
	LocalProtection bool
	HasERO          bool
	Hops            []PathHop
}

// Reset clears decoded fields while retaining the Hops backing array.
func (m *PathMessage) Reset() {
	hops := m.Hops[:0]
	*m = PathMessage{Hops: hops}
	if cap(m.Hops) == 0 {
		m.Hops = make([]PathHop, 0, 4)
	}
}

// ParsePathMessage strictly validates and compactly decodes one PCReq-like
// path message. The returned value owns its hop slice; the input byte slice
// is retained through Raw.
func ParsePathMessage(data []byte) (PathMessage, error) {
	var message PathMessage
	if err := DecodePathMessage(&message, data); err != nil {
		return PathMessage{}, err
	}
	if int(message.Header.Length) != len(data) {
		return PathMessage{}, lengthError(CodeTrailingBytes, int(message.Header.Length), "message", int(message.Header.Length), len(data), "trailing bytes after declared PCEP message")
	}
	return message, nil
}

// DecodePathMessage decodes into caller-owned storage. If message is reused,
// its Hops capacity is retained. The parser never writes beyond data.
func DecodePathMessage(message *PathMessage, data []byte) error {
	if message == nil {
		return protocolError(CodeShortMessageHeader, -1, "path-message", "nil destination")
	}
	message.Reset()

	header, err := ParseHeader(data)
	if err != nil {
		return err
	}
	declaredLength := int(header.Length)
	if declaredLength > len(data) {
		return lengthError(CodeTruncatedMessage, len(data), "message-length", declaredLength, len(data), "incomplete PCEP message")
	}

	frame := data[:declaredLength]
	message.Header = header
	message.Raw = frame

	pos := HeaderSize
	for pos < len(frame) {
		objectStart := pos
		objectHeader, err := parseObjectHeader(frame, pos)
		if err != nil {
			return err
		}
		objectEnd := objectStart + int(objectHeader.Length)
		if objectEnd > len(frame) {
			return lengthError(CodeObjectExceedsMessage, objectStart+2, "object-length", len(frame)-objectStart, int(objectHeader.Length), "object crosses message boundary")
		}

		body := frame[objectStart+ObjectHeaderSize : objectEnd]
		message.ObjectCount++
		if err := decodeCompactObject(message, objectHeader, body); err != nil {
			return err
		}
		pos = objectEnd
	}
	return nil
}

func decodeCompactObject(message *PathMessage, objectHeader ObjectHeader, body []byte) error {
	switch objectHeader.Class {
	case ClassRP:
		if objectHeader.ObjectType != ObjectTypeRP {
			return protocolError(CodeUnsupportedObjectType, -1, "object-type", "RP only defines type 1")
		}
		if len(body) < 8 {
			return lengthError(CodeShortRP, 0, "rp-body", 8, len(body), "RP fixed body is eight bytes")
		}
		message.RPRequestID = binary.BigEndian.Uint32(body[0:4])
		message.RPFlags = binary.BigEndian.Uint16(body[4:6])
		if len(body) > 8 {
			return validateTLVs(body[8:])
		}
		return nil

	case ClassEndPoints:
		switch objectHeader.ObjectType {
		case ObjectTypeEndPointsIPv4:
			if len(body) != 8 {
				return lengthError(CodeShortEndpoints, 0, "endpoints-ipv4", 8, len(body), "IPv4 endpoints require eight body bytes")
			}
			message.EndpointType = ObjectTypeEndPointsIPv4
			copy(message.SourceIPv4[:], body[0:4])
			copy(message.DestinationIPv4[:], body[4:8])
		case ObjectTypeEndPointsIPv6:
			if len(body) != 32 {
				return lengthError(CodeShortEndpoints, 0, "endpoints-ipv6", 32, len(body), "IPv6 endpoints require thirty-two body bytes")
			}
			message.EndpointType = ObjectTypeEndPointsIPv6
			copy(message.SourceIPv6[:], body[0:16])
			copy(message.DestinationIPv6[:], body[16:32])
		default:
			return protocolError(CodeUnsupportedEndpointType, -1, "object-type", "unsupported END-POINTS type")
		}
		return nil

	case ClassLSPA:
		if objectHeader.ObjectType != ObjectTypeLSPA {
			return protocolError(CodeUnsupportedObjectType, -1, "object-type", "LSPA only defines type 1")
		}
		if len(body) < 16 {
			return lengthError(CodeShortLSPA, 0, "lspa-body", 16, len(body), "LSPA fixed body is sixteen bytes")
		}
		message.HasLSPA = true
		message.ExcludeAny = binary.BigEndian.Uint32(body[0:4])
		message.IncludeAny = binary.BigEndian.Uint32(body[4:8])
		message.IncludeAll = binary.BigEndian.Uint32(body[8:12])
		message.SetupPriority = body[12]
		message.HoldingPriority = body[13]
		message.LSPAFlags = body[14]
		message.LocalProtection = body[14]&lspaLocalProtectionMask != 0
		if message.SetupPriority > 7 || message.HoldingPriority > 7 {
			return lengthError(CodeInvalidPriority, 12, "priority", 7, int(maxUint8(message.SetupPriority, message.HoldingPriority)), "priorities must be in 0..7")
		}
		if len(body) > 16 {
			return validateTLVs(body[16:])
		}
		return nil

	case ClassERO, ClassIRO, ClassRRO:
		if objectHeader.ObjectType != ObjectTypeRoute {
			return protocolError(CodeUnsupportedObjectType, -1, "object-type", "route object only defines type 1")
		}
		if objectHeader.Class == ClassERO {
			message.HasERO = true
		}
		return appendCompactHops(&message.Hops, body)
	}

	if objectHeader.Class == 0 || objectHeader.ObjectType == ObjectTypeReserved {
		return protocolError(CodeReservedObjectCode, -1, "object-class/type", "reserved object class/type")
	}
	return nil
}

func appendCompactHops(hops *[]PathHop, body []byte) error {
	pos := 0
	for pos < len(body) {
		if len(body)-pos < 2 {
			return lengthError(CodeShortSubobjectHeader, pos, "subobject-header", 2, len(body)-pos, "short route subobject")
		}
		first := body[pos]
		length := int(body[pos+1])
		if length < 2 {
			return lengthError(CodeSubobjectLengthTooSmall, pos+1, "subobject-length", 2, length, "subobject length includes type and length")
		}
		end := pos + length
		if end > len(body) {
			return lengthError(CodeSubobjectExceedsObject, pos+1, "subobject-length", len(body)-pos, length, "subobject crosses route object")
		}
		if length&3 != 0 {
			return lengthError(CodeSubobjectLengthAlignment, pos+1, "subobject-length", align4(length), length, "subobject length must be four-byte aligned")
		}

		raw := body[pos:end]
		hop := PathHop{
			Loose:  first&routeLooseMask != 0,
			Type:   first & routeTypeMask,
			Length: length,
		}
		if err := decodeCompactHop(&hop, raw); err != nil {
			return err
		}
		*hops = append(*hops, hop)
		pos = end
	}
	return nil
}

func decodeCompactHop(hop *PathHop, raw []byte) error {
	switch hop.Type {
	case RouteSubobjectIPv4Prefix:
		if hop.Length != 8 {
			return lengthError(CodeInvalidSubobject, -1, "ero-ipv4", 8, hop.Length, "IPv4 prefix subobject must be eight bytes")
		}
		hop.PrefixLength = raw[2]
		if hop.PrefixLength > 32 {
			return lengthError(CodeInvalidSubobject, -1, "prefix-length", 32, int(hop.PrefixLength), "IPv4 prefix length exceeds 32")
		}
		copy(hop.IPv4[:], raw[4:8])
	case RouteSubobjectIPv6Prefix:
		if hop.Length != 20 {
			return lengthError(CodeInvalidSubobject, -1, "ero-ipv6", 20, hop.Length, "IPv6 prefix subobject must be twenty bytes")
		}
		hop.PrefixLength = raw[2]
		if hop.PrefixLength > 128 {
			return lengthError(CodeInvalidSubobject, -1, "prefix-length", 128, int(hop.PrefixLength), "IPv6 prefix length exceeds 128")
		}
		copy(hop.IPv6[:], raw[4:20])
	case RouteSubobjectUnnumberedID:
		if hop.Length != 8 {
			return lengthError(CodeInvalidSubobject, -1, "ero-unnumbered", 8, hop.Length, "unnumbered subobject must be eight bytes")
		}
		hop.InterfaceID = binary.BigEndian.Uint32(raw[4:8])
	case RouteSubobjectASNumber:
		if hop.Length != 4 {
			return lengthError(CodeInvalidSubobject, -1, "ero-as", 4, hop.Length, "AS subobject must be four bytes")
		}
		hop.ASNumber = binary.BigEndian.Uint16(raw[2:4])
	}
	return nil
}

func validateTLVs(data []byte) error {
	pos := 0
	for pos < len(data) {
		if len(data)-pos < ObjectHeaderSize {
			return lengthError(CodeInvalidTLV, pos, "tlv-header", 4, len(data)-pos, "short TLV header")
		}
		valueLength := int(binary.BigEndian.Uint16(data[pos+2 : pos+4]))
		valueEnd := pos + 4 + valueLength
		if valueEnd > len(data) {
			return lengthError(CodeInvalidTLV, pos+2, "tlv-length", len(data)-pos-4, valueLength, "TLV value exceeds object")
		}
		wireLength := align4(4 + valueLength)
		if pos+wireLength > len(data) {
			return lengthError(CodeInvalidTLV, pos+2, "tlv-padding", len(data)-pos, wireLength, "TLV padding exceeds object")
		}
		pos += wireLength
	}
	return nil
}

// Validate performs the complete wire-boundary and fixed-field checks without
// constructing the object graph. It is the lowest-allocation admission path
// for a gateway that only needs to decide whether a frame is safe to parse.
func Validate(data []byte) error {
	header, err := ParseHeader(data)
	if err != nil {
		return err
	}
	declaredLength := int(header.Length)
	if declaredLength > len(data) {
		return lengthError(CodeTruncatedMessage, len(data), "message-length", declaredLength, len(data), "incomplete PCEP message")
	}
	return validateObjectChain(data[:declaredLength])
}

func validateObjectChain(frame []byte) error {
	pos := HeaderSize
	for pos < len(frame) {
		objectStart := pos
		objectHeader, err := parseObjectHeader(frame, pos)
		if err != nil {
			return err
		}
		objectEnd := objectStart + int(objectHeader.Length)
		if objectEnd > len(frame) {
			return lengthError(CodeObjectExceedsMessage, objectStart+2, "object-length", len(frame)-objectStart, int(objectHeader.Length), "object crosses message boundary")
		}
		body := frame[objectStart+ObjectHeaderSize : objectEnd]
		if err := validateObjectBody(objectHeader, body); err != nil {
			return err
		}
		pos = objectEnd
	}
	return nil
}

func validateObjectBody(objectHeader ObjectHeader, body []byte) error {
	switch objectHeader.Class {
	case ClassRP:
		if objectHeader.ObjectType != ObjectTypeRP {
			return protocolError(CodeUnsupportedObjectType, -1, "object-type", "RP only defines type 1")
		}
		if len(body) < 8 {
			return lengthError(CodeShortRP, 0, "rp-body", 8, len(body), "RP fixed body is eight bytes")
		}
		if len(body) > 8 {
			return validateTLVs(body[8:])
		}
		return nil
	case ClassEndPoints:
		switch objectHeader.ObjectType {
		case ObjectTypeEndPointsIPv4:
			if len(body) != 8 {
				return lengthError(CodeShortEndpoints, 0, "endpoints-ipv4", 8, len(body), "IPv4 endpoints require eight body bytes")
			}
		case ObjectTypeEndPointsIPv6:
			if len(body) != 32 {
				return lengthError(CodeShortEndpoints, 0, "endpoints-ipv6", 32, len(body), "IPv6 endpoints require thirty-two body bytes")
			}
		default:
			return protocolError(CodeUnsupportedEndpointType, -1, "object-type", "unsupported END-POINTS type")
		}
		return nil
	case ClassLSPA:
		if objectHeader.ObjectType != ObjectTypeLSPA {
			return protocolError(CodeUnsupportedObjectType, -1, "object-type", "LSPA only defines type 1")
		}
		if len(body) < 16 {
			return lengthError(CodeShortLSPA, 0, "lspa-body", 16, len(body), "LSPA fixed body is sixteen bytes")
		}
		if body[12] > 7 || body[13] > 7 {
			return lengthError(CodeInvalidPriority, 12, "priority", 7, int(maxUint8(body[12], body[13])), "priorities must be in 0..7")
		}
		if len(body) > 16 {
			return validateTLVs(body[16:])
		}
		return nil
	case ClassERO, ClassIRO, ClassRRO:
		if objectHeader.ObjectType != ObjectTypeRoute {
			return protocolError(CodeUnsupportedObjectType, -1, "object-type", "route object only defines type 1")
		}
		return validateRouteBody(body)
	}
	if objectHeader.Class == 0 || objectHeader.ObjectType == ObjectTypeReserved {
		return protocolError(CodeReservedObjectCode, -1, "object-class/type", "reserved object class/type")
	}
	return nil
}

func validateRouteBody(body []byte) error {
	pos := 0
	for pos < len(body) {
		if len(body)-pos < 2 {
			return lengthError(CodeShortSubobjectHeader, pos, "subobject-header", 2, len(body)-pos, "short route subobject")
		}
		length := int(body[pos+1])
		if length < 2 {
			return lengthError(CodeSubobjectLengthTooSmall, pos+1, "subobject-length", 2, length, "subobject length includes type and length")
		}
		end := pos + length
		if end > len(body) {
			return lengthError(CodeSubobjectExceedsObject, pos+1, "subobject-length", len(body)-pos, length, "subobject crosses route object")
		}
		if length&3 != 0 {
			return lengthError(CodeSubobjectLengthAlignment, pos+1, "subobject-length", align4(length), length, "subobject length must be four-byte aligned")
		}
		var hop PathHop
		if err := decodeCompactHop(&hop, body[pos:end]); err != nil {
			return err
		}
		pos = end
	}
	return nil
}
