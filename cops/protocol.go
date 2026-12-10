package cops

import (
	"encoding/binary"
	"errors"
	"fmt"
)

const (
	// Version1 is the only COPS protocol version defined by RFC 2748.
	Version1 uint8 = 1

	// FlagSolicited marks a solicited message.
	FlagSolicited uint8 = 0x01
	// FlagPEPRedirect marks a PEP redirect message.
	FlagPEPRedirect uint8 = 0x02
	// FlagClientSpecific marks client-specific decision data.
	FlagClientSpecific uint8 = 0x04
	reservedFlagMask   uint8 = 0x08
	headerSize         int   = 8
	objectHeaderSize   int   = 4
	MaxObjectLength    int   = 252
	// MaxFrameSize is the maximum accepted COPS message length, inclusive.
	MaxFrameSize int = 4 << 20
)

// MaxMessageLength is an alias retained for callers naming the header field.
const MaxMessageLength uint32 = uint32(MaxFrameSize)

// OpCode identifies the COPS operation in the common header.
type OpCode uint8

const (
	OpRequest             OpCode = 1
	OpDecision            OpCode = 2
	OpReport              OpCode = 3
	OpDeleteRequest       OpCode = 4
	OpSynchronizeState    OpCode = 5
	OpClientOpen          OpCode = 6
	OpClientAccept        OpCode = 7
	OpClientClose         OpCode = 8
	OpKeepAlive           OpCode = 9
	OpSynchronizeComplete OpCode = 10
)

// Valid reports whether op is an RFC 2748 operation code.
func (op OpCode) Valid() bool {
	return op >= OpRequest && op <= OpSynchronizeComplete
}

// String returns the short RFC name for the operation.
func (op OpCode) String() string {
	switch op {
	case OpRequest:
		return "REQUEST"
	case OpDecision:
		return "DECISION"
	case OpReport:
		return "RPT"
	case OpDeleteRequest:
		return "DRQ"
	case OpSynchronizeState:
		return "SSQ"
	case OpClientOpen:
		return "OPN"
	case OpClientAccept:
		return "CAT"
	case OpClientClose:
		return "CC"
	case OpKeepAlive:
		return "KA"
	case OpSynchronizeComplete:
		return "SSC"
	default:
		return fmt.Sprintf("unknown(%d)", uint8(op))
	}
}

// CNum identifies a COPS object class.
type CNum uint16

const (
	CNumHandle            CNum = 1
	CNumContext           CNum = 2
	CNumInInterface       CNum = 3
	CNumOutInterface      CNum = 4
	CNumReasonCode        CNum = 5
	CNumDecision          CNum = 6
	CNumLPDPDecision      CNum = 7
	CNumError             CNum = 8
	CNumClientSI          CNum = 9
	CNumKeepAliveTimer    CNum = 10
	CNumPEPIdentification CNum = 11
	CNumReportType        CNum = 12
	CNumPDPRedirect       CNum = 13
	CNumLastPDPAddress    CNum = 14
)

// CType identifies the type within a COPS object class.
type CType uint8

const (
	CTypeDefault         CType = 1
	CTypeIPv4            CType = 1
	CTypeIPv6            CType = 2
	CTypeDecisionFlags   CType = 1
	CTypeStatelessData   CType = 2
	CTypeReplacementData CType = 3
	CTypeClientDecision  CType = 4
	CTypeNamedDecision   CType = 5
)

// Header is the RFC 2748 eight-byte common header.
type Header struct {
	Version    uint8
	Flags      uint8
	Opcode     OpCode
	ClientType uint16
	Length     uint32
}

// Object is one four-byte-header object and its padded payload.
type Object struct {
	CNum   CNum
	CType  CType
	Length uint8
	Data   []byte
}

// Message is a decoded or encodable complete COPS frame.
type Message struct {
	Header  Header
	Objects []Object
	raw     []byte
}

// Raw returns the exact frame backing the decoded message.
func (m *Message) Raw() []byte {
	return m.raw
}

var (
	ErrInvalidArgument        = errors.New("cops: invalid argument")
	ErrFrameNotDrained        = errors.New("cops: decoded frame has not been drained")
	ErrUnsupportedVersion     = errors.New("cops: unsupported protocol version")
	ErrReservedFlag           = errors.New("cops: reserved header flag is set")
	ErrUnknownOpcode          = errors.New("cops: unknown op code")
	ErrShortMessageLength     = errors.New("cops: message length is shorter than eight bytes")
	ErrUnalignedMessageLength = errors.New("cops: message length is not four-byte aligned")
	ErrFrameTooLarge          = errors.New("cops: message exceeds four MiB decoder limit")
	ErrTruncatedObjectHeader  = errors.New("cops: truncated object header")
	ErrInvalidObjectLength    = errors.New("cops: object length is shorter than four bytes")
	ErrUnalignedObjectLength  = errors.New("cops: object length is not four-byte aligned")
	ErrObjectOverflow         = errors.New("cops: object length crosses the message boundary")
	ErrUnknownObjectType      = errors.New("cops: unknown C-Num/C-Type pair")
	ErrInvalidObjectSize      = errors.New("cops: invalid object size for C-Num/C-Type")
	ErrUnexpectedObject       = errors.New("cops: object is not allowed in this message")
	ErrDuplicateObject        = errors.New("cops: object appears more times than allowed")
	ErrMissingRequiredObject  = errors.New("cops: required object is missing")
	ErrConflictingLength      = errors.New("cops: header length does not match encoded length")
)

func decodeHeader(b []byte) (Header, error) {
	h := Header{
		Version:    b[0] >> 4,
		Flags:      b[0] & 0x0f,
		Opcode:     OpCode(b[1]),
		ClientType: binary.BigEndian.Uint16(b[2:4]),
		Length:     binary.BigEndian.Uint32(b[4:8]),
	}
	if err := validateHeader(h); err != nil {
		return Header{}, err
	}
	return h, nil
}

func validateHeader(h Header) error {
	if h.Version != Version1 {
		return fmt.Errorf("%w: got %d", ErrUnsupportedVersion, h.Version)
	}
	if h.Flags&reservedFlagMask != 0 {
		return fmt.Errorf("%w: 0x%02x", ErrReservedFlag, h.Flags)
	}
	if !h.Opcode.Valid() {
		return fmt.Errorf("%w: %d", ErrUnknownOpcode, uint8(h.Opcode))
	}
	if h.Length < uint32(headerSize) {
		return fmt.Errorf("%w: got %d", ErrShortMessageLength, h.Length)
	}
	if h.Length%4 != 0 {
		return fmt.Errorf("%w: got %d", ErrUnalignedMessageLength, h.Length)
	}
	if int(h.Length) > MaxFrameSize {
		return fmt.Errorf("%w: got %d, limit %d", ErrFrameTooLarge, h.Length, MaxFrameSize)
	}
	return nil
}

func validObjectType(cnum CNum, ctype CType) bool {
	switch cnum {
	case CNumHandle, CNumReasonCode, CNumError, CNumClientSI,
		CNumKeepAliveTimer, CNumPEPIdentification, CNumReportType:
		return ctype == CTypeDefault
	case CNumContext:
		return ctype == CTypeDefault
	case CNumInInterface, CNumOutInterface, CNumPDPRedirect, CNumLastPDPAddress:
		return ctype == CTypeIPv4 || ctype == CTypeIPv6
	case CNumDecision, CNumLPDPDecision:
		return ctype >= CTypeDecisionFlags && ctype <= CTypeNamedDecision
	default:
		return false
	}
}

func validObjectSize(o Object) bool {
	n := int(o.Length)
	if n < objectHeaderSize || n > MaxObjectLength || n%4 != 0 {
		return false
	}
	switch o.CNum {
	case CNumContext, CNumReasonCode, CNumError, CNumKeepAliveTimer, CNumReportType:
		return n == 8
	case CNumInInterface, CNumOutInterface, CNumPDPRedirect, CNumLastPDPAddress:
		if o.CType == CTypeIPv4 {
			return n == 8
		}
		return n == 20
	case CNumDecision, CNumLPDPDecision:
		return o.CType != CTypeDecisionFlags || n == 8
	default:
		return true
	}
}

func objectAllowed(op OpCode, cnum CNum) bool {
	switch op {
	case OpRequest:
		return cnum == CNumHandle || cnum == CNumContext ||
			cnum == CNumInInterface || cnum == CNumOutInterface ||
			cnum == CNumLPDPDecision || cnum == CNumClientSI
	case OpDecision:
		return cnum == CNumHandle || cnum == CNumContext || cnum == CNumDecision
	case OpReport:
		return cnum == CNumHandle || cnum == CNumReportType || cnum == CNumClientSI
	case OpDeleteRequest:
		return cnum == CNumHandle || cnum == CNumReasonCode || cnum == CNumClientSI
	case OpSynchronizeState, OpSynchronizeComplete:
		return cnum == CNumHandle
	case OpClientOpen:
		return cnum == CNumPEPIdentification || cnum == CNumLastPDPAddress ||
			cnum == CNumKeepAliveTimer || cnum == CNumClientSI
	case OpClientAccept:
		return cnum == CNumKeepAliveTimer || cnum == CNumPDPRedirect || cnum == CNumClientSI
	case OpClientClose:
		return cnum == CNumError || cnum == CNumPDPRedirect || cnum == CNumClientSI
	case OpKeepAlive:
		return false
	default:
		return false
	}
}

func validateSemantics(op OpCode, objects []Object) error {
	var counts [CNumLastPDPAddress + 1]int
	for _, obj := range objects {
		if !validObjectType(obj.CNum, obj.CType) {
			return fmt.Errorf("%w: C-Num=%d C-Type=%d", ErrUnknownObjectType, obj.CNum, obj.CType)
		}
		if !validObjectSize(obj) {
			return fmt.Errorf("%w: C-Num=%d C-Type=%d length=%d", ErrInvalidObjectSize, obj.CNum, obj.CType, obj.Length)
		}
		if !objectAllowed(op, obj.CNum) {
			return fmt.Errorf("%w: C-Num=%d in %s", ErrUnexpectedObject, obj.CNum, op)
		}
		counts[obj.CNum]++
		if maxObjectCount(obj.CNum) != 0 && counts[obj.CNum] > maxObjectCount(obj.CNum) {
			return duplicate(obj.CNum)
		}
	}

	switch op {
	case OpRequest, OpDecision:
		if counts[CNumHandle] != 1 {
			return missing(CNumHandle)
		}
		if counts[CNumContext] != 1 {
			return missing(CNumContext)
		}
	case OpReport:
		if counts[CNumHandle] != 1 {
			return missing(CNumHandle)
		}
		if counts[CNumReportType] != 1 {
			return missing(CNumReportType)
		}
	case OpDeleteRequest:
		if counts[CNumHandle] != 1 {
			return missing(CNumHandle)
		}
		if counts[CNumReasonCode] != 1 {
			return missing(CNumReasonCode)
		}
	case OpClientOpen:
		if counts[CNumPEPIdentification] != 1 {
			return missing(CNumPEPIdentification)
		}
	case OpClientClose:
		if counts[CNumError] != 1 {
			return missing(CNumError)
		}
	case OpClientAccept:
	}
	return nil
}

func maxObjectCount(cnum CNum) int {
	switch cnum {
	case CNumClientSI, CNumDecision, CNumLPDPDecision:
		return 0
	default:
		return 1
	}
}

func missing(cnum CNum) error {
	return fmt.Errorf("%w: C-Num=%d", ErrMissingRequiredObject, cnum)
}

func duplicate(cnum CNum) error {
	return fmt.Errorf("%w: C-Num=%d", ErrDuplicateObject, cnum)
}
