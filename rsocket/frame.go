package rsocket

import (
	"encoding/binary"
	"fmt"
)

const (
	// HeaderSize is the fixed RSocket frame header size: stream ID plus type/flags.
	HeaderSize = 6
	// LengthPrefixSize is the TCP transport's 24-bit length prefix size.
	LengthPrefixSize = 3
	// MinFrameLength is the smallest legal RSocket frame length.
	MinFrameLength = HeaderSize
	// MaxWireFrameLength is the maximum value of a 24-bit TCP frame length.
	MaxWireFrameLength = 1<<24 - 1
	// MaxStreamID is the largest legal 31-bit stream identifier.
	MaxStreamID = 1<<31 - 1
	// MaxDemand is the largest legal 31-bit Reactive Streams demand value.
	MaxDemand = 1<<31 - 1
)

// FrameType is the six-bit RSocket frame type encoded in the upper bits of the
// header's second 16-bit word.
type FrameType uint8

const (
	TypeReserved        FrameType = 0x00
	TypeSetup           FrameType = 0x01
	TypeLease           FrameType = 0x02
	TypeKeepalive       FrameType = 0x03
	TypeRequestResponse FrameType = 0x04
	TypeRequestFNF      FrameType = 0x05
	TypeRequestStream   FrameType = 0x06
	TypeRequestChannel  FrameType = 0x07
	TypeRequestN        FrameType = 0x08
	TypeCancel          FrameType = 0x09
	TypePayload         FrameType = 0x0A
	TypeError           FrameType = 0x0B
	TypeMetadataPush    FrameType = 0x0C
	TypeResume          FrameType = 0x0D
	TypeResumeOK        FrameType = 0x0E
	TypeExtension       FrameType = 0x3F
)

// String returns the canonical RSocket frame type name.
func (t FrameType) String() string {
	switch t {
	case TypeReserved:
		return "RESERVED"
	case TypeSetup:
		return "SETUP"
	case TypeLease:
		return "LEASE"
	case TypeKeepalive:
		return "KEEPALIVE"
	case TypeRequestResponse:
		return "REQUEST_RESPONSE"
	case TypeRequestFNF:
		return "REQUEST_FNF"
	case TypeRequestStream:
		return "REQUEST_STREAM"
	case TypeRequestChannel:
		return "REQUEST_CHANNEL"
	case TypeRequestN:
		return "REQUEST_N"
	case TypeCancel:
		return "CANCEL"
	case TypePayload:
		return "PAYLOAD"
	case TypeError:
		return "ERROR"
	case TypeMetadataPush:
		return "METADATA_PUSH"
	case TypeResume:
		return "RESUME"
	case TypeResumeOK:
		return "RESUME_OK"
	case TypeExtension:
		return "EXT"
	default:
		return fmt.Sprintf("UNKNOWN(0x%02X)", uint8(t))
	}
}

// Flags are the ten flag bits in the RSocket header. Their wire values are the
// low ten bits of the header word after the six-bit frame type.
type Flags uint16

const (
	// FlagNext indicates that a PAYLOAD contains application data.
	FlagNext Flags = 1 << 5 // 0x0020
	// FlagComplete indicates stream completion. In SETUP this reuses the bit as Lease.
	FlagComplete Flags = 1 << 6 // 0x0040
	// FlagFollow indicates that another fragment follows. In SETUP/KEEPALIVE this
	// reuses the bit as ResumeEnable / Respond.
	FlagFollow Flags = 1 << 7 // 0x0080
	// FlagMetadata indicates that a 24-bit metadata length is present.
	FlagMetadata Flags = 1 << 8 // 0x0100
	// FlagIgnore indicates that an unknown frame may be ignored.
	FlagIgnore Flags = 1 << 9 // 0x0200
)

// Context-specific aliases for reused flag positions.
const (
	FlagSetupResume      Flags = FlagFollow
	FlagSetupLease       Flags = FlagComplete
	FlagKeepaliveRespond Flags = FlagFollow
)

// Has reports whether all bits in flag are set.
func (f Flags) Has(flag Flags) bool { return f&flag == flag }

// ErrorCode is the 32-bit RSocket error code carried by an ERROR frame.
type ErrorCode uint32

const (
	ErrorCodeReserved         ErrorCode = 0x00000000
	ErrorCodeInvalidSetup     ErrorCode = 0x00000001
	ErrorCodeUnsupportedSetup ErrorCode = 0x00000002
	ErrorCodeRejectedSetup    ErrorCode = 0x00000003
	ErrorCodeRejectedResume   ErrorCode = 0x00000004
	ErrorCodeConnectionError  ErrorCode = 0x00000101
	ErrorCodeConnectionBusy   ErrorCode = 0x00000102
	ErrorCodeProtocolError    ErrorCode = 0x00000103
	ErrorCodeNotImplemented   ErrorCode = 0x00000104
	ErrorCodeApplicationError ErrorCode = 0x00000201
	ErrorCodeRejected         ErrorCode = 0x00000202
	ErrorCodeCanceled         ErrorCode = 0x00000203
	ErrorCodeInvalid          ErrorCode = 0x00000204
)

// String returns the canonical error-code name for known codes.
func (c ErrorCode) String() string {
	switch c {
	case ErrorCodeInvalidSetup:
		return "INVALID_SETUP"
	case ErrorCodeUnsupportedSetup:
		return "UNSUPPORTED_SETUP"
	case ErrorCodeRejectedSetup:
		return "REJECTED_SETUP"
	case ErrorCodeRejectedResume:
		return "REJECTED_RESUME"
	case ErrorCodeConnectionError:
		return "CONNECTION_ERROR"
	case ErrorCodeConnectionBusy:
		return "CONNECTION_BUSY"
	case ErrorCodeProtocolError:
		return "PROTOCOL_ERROR"
	case ErrorCodeNotImplemented:
		return "NOT_IMPLEMENTED"
	case ErrorCodeApplicationError:
		return "APPLICATION_ERROR"
	case ErrorCodeRejected:
		return "REJECTED"
	case ErrorCodeCanceled:
		return "CANCELED"
	case ErrorCodeInvalid:
		return "INVALID"
	default:
		return fmt.Sprintf("ERROR_CODE(0x%08X)", uint32(c))
	}
}

// SetupInfo contains the type-specific fields of a SETUP frame. Timing fields
// are milliseconds.
type SetupInfo struct {
	Major             uint16
	Minor             uint16
	KeepaliveInterval uint32
	MaxLifetime       uint32
	MetadataMIMEType  string
	DataMIMEType      string
	ResumeToken       []byte
	Metadata          []byte
	Data              []byte
}

// ResumeInfo contains the type-specific fields of a RESUME frame. Positions are
// protocol byte positions used by resume/replay tracking.
type ResumeInfo struct {
	Major                        uint16
	Minor                        uint16
	ResumeToken                  []byte
	FirstAvailableClientPosition uint64
	LastReceivedServerPosition   uint64
}

// Frame is a decoded or encodable RSocket frame. Byte slices returned by the
// decoder own their backing array and remain valid after Feed returns.
type Frame struct {
	StreamID uint32
	Type     FrameType
	Flags    Flags

	// Metadata and Data are used by payload-bearing frames.
	Metadata []byte
	Data     []byte

	// RequestN is used by REQUEST_STREAM, REQUEST_CHANNEL and REQUEST_N.
	RequestN uint32

	// Position is used by KEEPALIVE and RESUME_OK. Position2 is used by RESUME.
	Position  uint64
	Position2 uint64

	// Lease fields.
	LeaseRequests uint32
	LeaseTTL      uint32

	// Error and extension fields.
	ErrorCode    ErrorCode
	ExtendedType uint32

	// Setup and Resume carry their complete type-specific payloads.
	Setup  *SetupInfo
	Resume *ResumeInfo

	// raw owns the decoded wire bytes for frames produced by DecodeFrame. It is
	// nil for frames constructed by callers.
	raw []byte
}

func readUint24(b []byte) uint32 {
	return uint32(b[0])<<16 | uint32(b[1])<<8 | uint32(b[2])
}

func appendUint16(dst []byte, value uint16) []byte {
	var encoded [2]byte
	binary.BigEndian.PutUint16(encoded[:], value)
	return append(dst, encoded[:]...)
}

func appendUint24(dst []byte, value uint32) []byte {
	return append(dst, byte(value>>16), byte(value>>8), byte(value))
}

func appendUint32(dst []byte, value uint32) []byte {
	var encoded [4]byte
	binary.BigEndian.PutUint32(encoded[:], value)
	return append(dst, encoded[:]...)
}

func appendUint64(dst []byte, value uint64) []byte {
	var encoded [8]byte
	binary.BigEndian.PutUint64(encoded[:], value)
	return append(dst, encoded[:]...)
}

func cloneBytes(source []byte) []byte {
	if source == nil {
		return nil
	}
	return append(make([]byte, 0, len(source)), source...)
}
