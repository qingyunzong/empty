package pcep

import "encoding/binary"

const (
	// HeaderSize is the fixed PCEP common message header size.
	HeaderSize = 4
	// ObjectHeaderSize is the fixed PCEP common object header size.
	ObjectHeaderSize = 4
	// Version1 is the only PCEP protocol version defined by RFC 5440.
	Version1 byte = 1
	// MaxMessageLength is the largest value representable by Message-Length.
	MaxMessageLength = 65535
)

// MessageType is the PCEP common header Message-Type field.
type MessageType uint8

const (
	MessageOpen         MessageType = 1
	MessageKeepalive    MessageType = 2
	MessagePCReq        MessageType = 3
	MessagePCRep        MessageType = 4
	MessageNotification MessageType = 5
	MessageError        MessageType = 6
	MessageClose        MessageType = 7
	MessagePCMonReq     MessageType = 8
	MessagePCMonRep     MessageType = 9
	MessageReport       MessageType = 10
	MessageUpdate       MessageType = 11
)

// PCEP object classes assigned by IANA/RFC 5440.
const (
	ClassOpen          uint8 = 1
	ClassRP            uint8 = 2
	ClassNoPath        uint8 = 3
	ClassEndPoints     uint8 = 4
	ClassBandwidth     uint8 = 5
	ClassMetric        uint8 = 6
	ClassERO           uint8 = 7
	ClassRRO           uint8 = 8
	ClassLSPA          uint8 = 9
	ClassIRO           uint8 = 10
	ClassSVEC          uint8 = 11
	ClassNotification  uint8 = 12
	ClassPCEPError     uint8 = 13
	ClassLoadBalancing uint8 = 14
	ClassClose         uint8 = 15
)

// Object types used by the path-request objects decoded by this package.
const (
	ObjectTypeReserved      uint8 = 0
	ObjectTypeRP            uint8 = 1
	ObjectTypeEndPointsIPv4 uint8 = 1
	ObjectTypeEndPointsIPv6 uint8 = 2
	ObjectTypeRoute         uint8 = 1
	ObjectTypeLSPA          uint8 = 1
)

// ERO/IRO/RRO subobject types inherited from RSVP-TE.
const (
	RouteSubobjectIPv4Prefix   uint8 = 1
	RouteSubobjectIPv6Prefix   uint8 = 2
	RouteSubobjectUnnumberedID uint8 = 4
	RouteSubobjectASNumber     uint8 = 32
)

const (
	messageVersionMask byte = 0xe0
	messageVersionOne  byte = 0x20
	messageFlagsMask   byte = 0x1f

	objectOTShift   = 4
	objectResShift  = 2
	objectPFlagMask = 0x02
	objectIFlagMask = 0x01

	routeLooseMask byte = 0x80
	routeTypeMask  byte = 0x7f
)

// Header is the decoded PCEP common message header.
type Header struct {
	Version uint8
	Flags   uint8
	Type    MessageType
	Length  uint16
}

// ObjectHeader is the decoded common PCEP object header.
type ObjectHeader struct {
	Class      uint8
	ObjectType uint8
	Reserved   uint8
	P          bool
	I          bool
	Length     uint16
}

// ParseHeader validates and decodes the four-byte common message header.
// It does not read beyond data.
func ParseHeader(data []byte) (Header, error) {
	if len(data) < HeaderSize {
		return Header{}, lengthError(
			CodeShortMessageHeader, len(data), "common-header",
			HeaderSize, len(data), "PCEP common header is four bytes")
	}

	first := data[0]
	version := first >> 5
	if version != Version1 || first&messageVersionMask != messageVersionOne {
		return Header{}, protocolError(
			CodeInvalidVersion, 0, "version",
			"unsupported PCEP version; RFC 5440 requires version 1")
	}

	length := binary.BigEndian.Uint16(data[2:4])
	if length < HeaderSize {
		return Header{}, lengthError(
			CodeMessageLengthTooSmall, 2, "message-length",
			HeaderSize, int(length), "message length includes the four-byte common header")
	}

	return Header{
		Version: version,
		Flags:   first & messageFlagsMask,
		Type:    MessageType(data[1]),
		Length:  length,
	}, nil
}

func parseObjectHeader(data []byte, offset int) (ObjectHeader, error) {
	if len(data)-offset < ObjectHeaderSize {
		return ObjectHeader{}, lengthError(
			CodeShortObjectHeader, offset, "object-header",
			ObjectHeaderSize, len(data)-offset, "PCEP object header is four bytes")
	}

	second := data[offset+1]
	length := binary.BigEndian.Uint16(data[offset+2 : offset+4])
	if length < ObjectHeaderSize {
		return ObjectHeader{}, lengthError(
			CodeObjectLengthTooSmall, offset+2, "object-length",
			ObjectHeaderSize, int(length), "object length includes the four-byte header")
	}
	if length&3 != 0 {
		return ObjectHeader{}, lengthError(
			CodeObjectLengthAlignment, offset+2, "object-length",
			align4(int(length)), int(length),
			"object length must be a multiple of four")
	}

	return ObjectHeader{
		Class:      data[offset],
		ObjectType: second >> objectOTShift,
		Reserved:   (second >> objectResShift) & 0x03,
		P:          second&objectPFlagMask != 0,
		I:          second&objectIFlagMask != 0,
		Length:     length,
	}, nil
}

func encodeMessageHeader(messageType MessageType, length uint16) [HeaderSize]byte {
	var header [HeaderSize]byte
	header[0] = messageVersionOne
	header[1] = byte(messageType)
	binary.BigEndian.PutUint16(header[2:4], length)
	return header
}

func encodeObjectHeader(class, objectType uint8, p, i bool, length uint16) [ObjectHeaderSize]byte {
	var header [ObjectHeaderSize]byte
	header[0] = class
	header[1] = (objectType & 0x0f) << objectOTShift
	if p {
		header[1] |= objectPFlagMask
	}
	if i {
		header[1] |= objectIFlagMask
	}
	binary.BigEndian.PutUint16(header[2:4], length)
	return header
}

// align4 returns the smallest multiple of four not smaller than value.
func align4(value int) int { return (value + 3) &^ 3 }

// wrapObject prepends a common object header and zero-pads the body to a
// four-byte boundary. Padding is included in Object-Length.
func wrapObject(class, objectType uint8, p, i bool, body []byte) ([]byte, error) {
	total := align4(ObjectHeaderSize + len(body))
	if total > MaxMessageLength {
		return nil, lengthError(CodeObjectLengthTooSmall, -1, "object-length", MaxMessageLength, total, "object too large")
	}
	out := make([]byte, total)
	header := encodeObjectHeader(class, objectType, p, i, uint16(total))
	copy(out[:ObjectHeaderSize], header[:])
	copy(out[ObjectHeaderSize:], body)
	return out, nil
}

// EncodeMessage concatenates already encoded objects behind a common header.
func EncodeMessage(messageType MessageType, objects ...[]byte) ([]byte, error) {
	objectBytes := 0
	for _, object := range objects {
		if len(object) < ObjectHeaderSize {
			return nil, protocolError(CodeShortObjectHeader, -1, "object", "encoded object is shorter than its header")
		}
		objectBytes += len(object)
	}
	total := HeaderSize + objectBytes
	if total > MaxMessageLength {
		return nil, lengthError(CodeMessageLengthTooSmall, 2, "message-length", MaxMessageLength, total, "encoded message exceeds uint16 length")
	}
	out := make([]byte, total)
	header := encodeMessageHeader(messageType, uint16(total))
	copy(out[:HeaderSize], header[:])
	pos := HeaderSize
	for _, object := range objects {
		copy(out[pos:], object)
		pos += len(object)
	}
	return out, nil
}
