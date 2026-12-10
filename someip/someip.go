// Package someip implements streaming encoding and decoding of SOME/IP
// and SOME/IP-TP traffic for an automotive central-compute domain
// controller.
//
// The Decoder accepts an arbitrary byte stream (whole frames, random
// chunks or byte-by-byte) and yields fully validated SOME/IP messages,
// transparently reassembling SOME/IP-TP segmented payloads. All
// reassembly and pending-buffer memory is strictly bounded by a
// configurable limit (4 MiB by default) so malformed or hostile traffic
// cannot exhaust memory or panic the hosting goroutine.
package someip

import (
	"encoding/binary"
	"errors"
	"fmt"
)

const (
	// HeaderSize is the size of the fixed SOME/IP header in bytes.
	HeaderSize = 16
	// lengthFieldMin is the minimum legal value of the SOME/IP length
	// field: request ID (4) + protocol version (1) + interface
	// version (1) + message type (1) + return code (1).
	lengthFieldMin = 8
	// ProtocolVersion is the only SOME/IP protocol version accepted.
	ProtocolVersion = 0x01
	// TPHeaderSize is the size of the SOME/IP-TP segment header.
	TPHeaderSize = 4
	// TPSegmentAlignment is the alignment unit of SOME/IP-TP segment
	// offsets and of every non-final segment payload.
	TPSegmentAlignment = 16

	// tpOffsetMask selects the 28-bit segment offset (in 16-byte
	// units) of a TP header word.
	tpOffsetMask = 0xFFFFFFF0
	// tpReservedMask selects the reserved bits of a TP header word.
	tpReservedMask = 0x0000000E
	// tpMoreFlag selects the "more segments follow" bit.
	tpMoreFlag = 0x00000001

	// MaxPayload is the largest payload a single SOME/IP message may
	// carry, derived from the 32-bit length field.
	MaxPayload = 0xFFFFFFFF - lengthFieldMin
)

// MessageType is the SOME/IP message type field.
type MessageType uint8

const (
	MTRequest           MessageType = 0x00
	MTRequestNoReturn   MessageType = 0x01
	MTNotification      MessageType = 0x02
	MTResponse          MessageType = 0x80
	MTError             MessageType = 0x81
	tpFlag              MessageType = 0x20
	MTTPRequest         MessageType = MTRequest | tpFlag
	MTTPRequestNoReturn MessageType = MTRequestNoReturn | tpFlag
	MTTPNotification    MessageType = MTNotification | tpFlag
	MTTPResponse        MessageType = MTResponse | tpFlag
	MTTPError           MessageType = MTError | tpFlag
)

// TP reports whether the message type carries the SOME/IP-TP flag.
func (t MessageType) TP() bool { return t&tpFlag != 0 }

// Base returns the message type with the TP flag cleared.
func (t MessageType) Base() MessageType { return t &^ tpFlag }

// WithTP returns the message type with the TP flag set.
func (t MessageType) WithTP() MessageType { return t | tpFlag }

// Valid reports whether the message type is one of the values defined
// by the SOME/IP specification.
func (t MessageType) Valid() bool {
	switch t.Base() {
	case MTRequest, MTRequestNoReturn, MTNotification, MTResponse, MTError:
		return true
	}
	return false
}

// ReturnCode is the SOME/IP return code field.
type ReturnCode uint8

const (
	EOk                 ReturnCode = 0x00
	ENotOk              ReturnCode = 0x01
	EUnknownService     ReturnCode = 0x02
	EUnknownMethod      ReturnCode = 0x03
	ENotReady           ReturnCode = 0x04
	ENotReachable       ReturnCode = 0x05
	ETimeout            ReturnCode = 0x06
	EWrongProtocolVer   ReturnCode = 0x07
	EWrongInterfaceVer  ReturnCode = 0x08
	EMalformedMessage   ReturnCode = 0x09
	EUnknownMessageType ReturnCode = 0x0A
	// MaxReturnCode is the highest return code value reserved by the
	// specification (0x20-0x5F are service specific error codes).
	MaxReturnCode ReturnCode = 0x5F
)

// Valid reports whether the return code is inside the range defined by
// the SOME/IP specification.
func (c ReturnCode) Valid() bool { return c <= MaxReturnCode }

// Message is a decoded SOME/IP message. Reassembled SOME/IP-TP
// messages keep their TP-flagged message type and carry the full
// payload.
type Message struct {
	MessageID        uint32
	RequestID        uint32
	InterfaceVersion uint8
	MessageType      MessageType
	ReturnCode       ReturnCode
	Payload          []byte
}

// validateRC checks the return code against the message type.
func (m *Message) validateRC() error {
	if !m.ReturnCode.Valid() {
		return ErrReturnCode
	}
	switch m.MessageType.Base() {
	case MTResponse:
		// Any in-range return code is legal on a response.
	case MTError:
		if m.ReturnCode == EOk {
			return ErrReturnCode
		}
	default:
		if m.ReturnCode != EOk {
			return ErrReturnCode
		}
	}
	return nil
}

// Validate checks the message for specification compliance.
func (m *Message) Validate() error {
	if !m.MessageType.Valid() {
		return ErrMessageType
	}
	if err := m.validateRC(); err != nil {
		return err
	}
	if len(m.Payload) > MaxPayload {
		return ErrFrameTooLarge
	}
	return nil
}

// Marshal encodes a single SOME/IP message.
func Marshal(m *Message) ([]byte, error) { return m.AppendTo(nil) }

// AppendTo encodes the message onto dst and returns the extended
// slice, allowing zero-allocation encoding into a reused buffer.
func (m *Message) AppendTo(dst []byte) ([]byte, error) {
	if err := m.Validate(); err != nil {
		return nil, err
	}
	var hdr [HeaderSize]byte
	binary.BigEndian.PutUint32(hdr[0:4], m.MessageID)
	binary.BigEndian.PutUint32(hdr[4:8], uint32(len(m.Payload))+lengthFieldMin)
	binary.BigEndian.PutUint32(hdr[8:12], m.RequestID)
	hdr[12] = ProtocolVersion
	hdr[13] = m.InterfaceVersion
	hdr[14] = byte(m.MessageType)
	hdr[15] = byte(m.ReturnCode)
	dst = append(dst, hdr[:]...)
	return append(dst, m.Payload...), nil
}

// MarshalTP encodes a message as a sequence of SOME/IP-TP segment
// frames. segmentSize is the number of payload bytes carried by each
// non-final segment and must be a positive multiple of
// TPSegmentAlignment. The message type of the produced frames carries
// the TP flag.
func MarshalTP(m *Message, segmentSize int) ([][]byte, error) {
	if segmentSize <= 0 || segmentSize%TPSegmentAlignment != 0 {
		return nil, ErrTPSegmentSize
	}
	if len(m.Payload) == 0 {
		return nil, ErrTPEmptyPayload
	}
	tm := *m
	tm.MessageType = m.MessageType.WithTP()
	tm.Payload = nil
	if err := tm.Validate(); err != nil {
		return nil, err
	}
	nseg := (len(m.Payload) + segmentSize - 1) / segmentSize
	if (nseg-1)*segmentSize > tpOffsetMask {
		return nil, ErrFrameTooLarge
	}
	out := make([][]byte, 0, nseg)
	for i := 0; i < nseg; i++ {
		start := i * segmentSize
		end := start + segmentSize
		if end > len(m.Payload) {
			end = len(m.Payload)
		}
		tp := uint32(start) & tpOffsetMask
		if i < nseg-1 {
			tp |= tpMoreFlag
		}
		seg := tm
		seg.Payload = make([]byte, 0, TPHeaderSize+end-start)
		var tph [TPHeaderSize]byte
		binary.BigEndian.PutUint32(tph[:], tp)
		seg.Payload = append(seg.Payload, tph[:]...)
		seg.Payload = append(seg.Payload, m.Payload[start:end]...)
		b, err := Marshal(&seg)
		if err != nil {
			return nil, err
		}
		out = append(out, b)
	}
	return out, nil
}

// Sentinel errors reported by Decoder and the encoders. Errors
// returned from Decoder.Feed are wrapped in *Error carrying the
// absolute stream offset of the offending frame; use errors.Is to
// match these sentinels.
var (
	ErrLengthTooSmall  = errors.New("someip: length field smaller than minimum header")
	ErrFrameTooLarge   = errors.New("someip: declared frame exceeds configured memory limit")
	ErrBufferLimit     = errors.New("someip: configured memory limit exceeded")
	ErrProtocolVersion = errors.New("someip: unsupported protocol version")
	ErrMessageType     = errors.New("someip: unknown message type")
	ErrReturnCode      = errors.New("someip: invalid return code")

	ErrTPSegmentSize   = errors.New("someip: tp segment size must be a positive multiple of 16")
	ErrTPEmptyPayload  = errors.New("someip: tp encoding requires a non-empty payload")
	ErrTPSegmentShort  = errors.New("someip: tp segment shorter than tp header")
	ErrTPReservedBits  = errors.New("someip: tp header reserved bits not zero")
	ErrTPEmptySegment  = errors.New("someip: tp segment carries no data")
	ErrTPMisaligned    = errors.New("someip: non-final tp segment not aligned to 16 bytes")
	ErrTPOverlap       = errors.New("someip: tp segment overlaps previously received data")
	ErrTPOutOfRange    = errors.New("someip: tp segment exceeds announced total length")
	ErrTPInconsistent  = errors.New("someip: tp segments disagree on header or total length")
	ErrTooManySessions = errors.New("someip: too many concurrent tp sessions")
)

// Error is a fatal stream decoding failure. Offset is the absolute
// byte offset in the stream at which the offending frame starts.
type Error struct {
	Offset int64
	Err    error
}

func (e *Error) Error() string {
	return fmt.Sprintf("someip: stream offset %d: %v", e.Offset, e.Err)
}

func (e *Error) Unwrap() error { return e.Err }
