package pcep

// Message is a decoded PCEP common-header message and its validated object chain.
type Message struct {
	Header    Header
	Raw       []byte
	Objects   []Object
	RP        *RP
	Endpoints *Endpoints
	LSPA      *LSPA
	ERO       *Route
}

// Object is one validated PCEP object. The typed fields are populated for
// RP, END-POINTS, LSPA and ERO; unknown objects retain their raw body.
type Object struct {
	Header    ObjectHeader
	Offset    int
	Raw       []byte
	Body      []byte
	RP        *RP
	Endpoints *Endpoints
	LSPA      *LSPA
	Route     *Route
}

// PathRequest is the strict decoded view of an RFC 5440 PCReq path message.
type PathRequest struct {
	Message   *Message
	RP        *RP
	Endpoints *Endpoints
	LSPA      *LSPA
	ERO       *Route
}

// Parse decodes one complete PCEP message. data must contain exactly the
// frame declared by its 16-bit Message-Length; trailing bytes are rejected.
func Parse(data []byte) (*Message, error) {
	message, consumed, err := DecodeMessage(data)
	if err != nil {
		return nil, err
	}
	if consumed != len(data) {
		return nil, lengthError(
			CodeTrailingBytes, consumed, "message",
			consumed, len(data), "trailing bytes after declared PCEP message")
	}
	return message, nil
}

// DecodeMessage decodes one PCEP frame at the beginning of data and returns
// the declared frame length. It is suitable for TCP stream accumulation.
func DecodeMessage(data []byte) (*Message, int, error) {
	header, err := ParseHeader(data)
	if err != nil {
		return nil, 0, err
	}

	declaredLength := int(header.Length)
	if declaredLength > len(data) {
		return nil, 0, lengthError(
			CodeTruncatedMessage, len(data), "message-length",
			declaredLength, len(data), "incomplete PCEP message")
	}

	frame := data[:declaredLength]
	message := &Message{
		Header:  header,
		Raw:     frame,
		Objects: make([]Object, 0, 8),
	}
	if err := parseObjectChain(message, frame); err != nil {
		return nil, 0, err
	}
	return message, declaredLength, nil
}

// ParsePathRequest strictly decodes a PCReq message containing RP and
// END-POINTS. LSPA and ERO are validated when present.
func ParsePathRequest(data []byte) (*PathRequest, error) {
	message, err := Parse(data)
	if err != nil {
		return nil, err
	}
	if message.Header.Type != MessagePCReq {
		return nil, protocolError(
			CodeWrongMessageType, 1, "message-type",
			"ParsePathRequest requires Message-Type=3 (PCReq)")
	}
	if message.RP == nil {
		return nil, protocolError(CodeMissingRP, HeaderSize, "RP", "PCReq must contain an RP object")
	}
	if message.RP.RequestID == 0 {
		return nil, protocolError(CodeInvalidRequestID, HeaderSize+ObjectHeaderSize, "rp-id", "RP-ID zero is reserved and invalid")
	}
	if message.Endpoints == nil {
		return nil, protocolError(CodeMissingEndpoints, HeaderSize, "END-POINTS", "PCReq must contain an END-POINTS object")
	}
	if err := validatePathObjectOrder(message.Objects); err != nil {
		return nil, err
	}

	return &PathRequest{
		Message:   message,
		RP:        message.RP,
		Endpoints: message.Endpoints,
		LSPA:      message.LSPA,
		ERO:       message.ERO,
	}, nil
}

func parseObjectChain(message *Message, frame []byte) error {
	pos := HeaderSize
	for pos < len(frame) {
		objectStart := pos
		header, err := parseObjectHeader(frame, pos)
		if err != nil {
			return err
		}

		objectEnd := objectStart + int(header.Length)
		if objectEnd > len(frame) {
			return lengthError(
				CodeObjectExceedsMessage, objectStart+2, "object-length",
				len(frame)-objectStart, int(header.Length),
				"object crosses the declared message boundary")
		}

		object := Object{
			Header: header,
			Offset: objectStart,
			Raw:    frame[objectStart:objectEnd],
			Body:   frame[objectStart+ObjectHeaderSize : objectEnd],
		}
		if err := decodeObjectBody(&object); err != nil {
			return err
		}

		message.Objects = append(message.Objects, object)
		attachKnownObjects(message, &message.Objects[len(message.Objects)-1])
		pos = objectEnd
	}
	return nil
}

func attachKnownObjects(message *Message, object *Object) {
	switch object.Header.Class {
	case ClassRP:
		if message.RP == nil {
			message.RP = object.RP
		}
	case ClassEndPoints:
		if message.Endpoints == nil {
			message.Endpoints = object.Endpoints
		}
	case ClassLSPA:
		if message.LSPA == nil {
			message.LSPA = object.LSPA
		}
	case ClassERO:
		if message.ERO == nil {
			message.ERO = object.Route
		}
	}
}

func decodeObjectBody(object *Object) error {
	header := object.Header
	switch header.Class {
	case ClassRP:
		if header.ObjectType != ObjectTypeRP {
			return protocolError(CodeUnsupportedObjectType, object.Offset+1, "object-type", "RP only defines object type 1")
		}
		rp, err := DecodeRP(object.Body)
		if err != nil {
			return err
		}
		object.RP = rp
	case ClassEndPoints:
		if header.ObjectType != ObjectTypeEndPointsIPv4 && header.ObjectType != ObjectTypeEndPointsIPv6 {
			return protocolError(CodeUnsupportedObjectType, object.Offset+1, "object-type", "END-POINTS supports IPv4 type 1 and IPv6 type 2")
		}
		endpoints, err := DecodeEndpoints(header.ObjectType, object.Body)
		if err != nil {
			return err
		}
		object.Endpoints = endpoints
	case ClassLSPA:
		if header.ObjectType != ObjectTypeLSPA {
			return protocolError(CodeUnsupportedObjectType, object.Offset+1, "object-type", "LSPA only defines object type 1")
		}
		lspa, err := DecodeLSPA(object.Body)
		if err != nil {
			return err
		}
		object.LSPA = lspa
	case ClassERO, ClassIRO, ClassRRO:
		if header.ObjectType != ObjectTypeRoute {
			return protocolError(CodeUnsupportedObjectType, object.Offset+1, "object-type", "route object only defines object type 1")
		}
		route, err := DecodeRoute(object.Body)
		if err != nil {
			return err
		}
		object.Route = route
	}

	if header.Class == 0 || header.ObjectType == ObjectTypeReserved {
		return protocolError(CodeReservedObjectCode, object.Offset, "object-class/type", "object class 0 and object type 0 are reserved")
	}
	return nil
}

func validatePathObjectOrder(objects []Object) error {
	rpIndex := -1
	endpointIndex := -1
	lspaIndex := -1
	eroIndex := -1
	for i := range objects {
		switch objects[i].Header.Class {
		case ClassRP:
			if rpIndex < 0 {
				rpIndex = i
			}
		case ClassEndPoints:
			if endpointIndex < 0 {
				endpointIndex = i
			}
		case ClassLSPA:
			if lspaIndex < 0 {
				lspaIndex = i
			}
		case ClassERO:
			if eroIndex < 0 {
				eroIndex = i
			}
		}
	}
	if rpIndex >= 0 && endpointIndex >= 0 && rpIndex > endpointIndex {
		return protocolError(CodeUnsupportedObjectType, objects[endpointIndex].Offset, "object-order", "RP must precede END-POINTS in a PCReq request")
	}
	if endpointIndex >= 0 && lspaIndex >= 0 && lspaIndex < endpointIndex {
		return protocolError(CodeUnsupportedObjectType, objects[lspaIndex].Offset, "object-order", "LSPA must follow END-POINTS")
	}
	if lspaIndex >= 0 && eroIndex >= 0 && eroIndex < lspaIndex {
		return protocolError(CodeUnsupportedObjectType, objects[eroIndex].Offset, "object-order", "ERO must follow LSPA in the PCReq request chain")
	}
	return nil
}
