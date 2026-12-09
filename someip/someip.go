// Package someip provides a hardened, allocation-aware SOME/IP and
// SOME/IP-SD (Service Discovery) codec for a vehicle Ethernet security
// gateway.
//
// The package validates every length, enumeration and cross-reference field
// before touching memory, so malformed or adversarial input can never cause an
// out-of-bounds panic. The streaming Decoder accepts arbitrary TCP
// segmentation: feeding one byte at a time or an entire reassembled stream
// produces exactly the same sequence of decoded messages.
//
// All parsing is deterministic and the package holds no mutable global
// state, therefore it is race-free under the Go race detector. A Decoder is
// single-goroutine; independent Decoders are safe to use concurrently.
package someip

import (
	"encoding/binary"
	"errors"
	"io"
)

// HeaderSize is the fixed size of a SOME/IP base header in bytes.
const HeaderSize = 16

// BasePayloadSize is the minimum value of the 32-bit Length field: it covers
// the eight trailing base-header bytes (Request ID through Return Code).
const BasePayloadSize = 8

// MaxSDU is the largest Length field value accepted by a default Decoder.
// 1 MiB comfortably exceeds the largest realistic SOME/IP SDU while bounding
// the memory an attacker can make a Decoder buffer.
const MaxSDU = 1 << 20

// ProtocolVersion is the only supported SOME/IP protocol version.
const ProtocolVersion byte = 0x01

// Message type enumeration (SOME/IP TP message types are included).
const (
	MsgTypeRequest            byte = 0x00
	MsgTypeRequestNoReturn    byte = 0x01
	MsgTypeNotification       byte = 0x02
	MsgTypeRequestAck         byte = 0x40
	MsgTypeRequestNoReturnAck byte = 0x41
	MsgTypeNotificationAck    byte = 0x42
	MsgTypeResponse           byte = 0x80
	MsgTypeError              byte = 0x81
	MsgTypeResponseAck        byte = 0xC0
	MsgTypeErrorAck           byte = 0xC1
	MsgTypeTPRequest          byte = 0x20
	MsgTypeTPRequestNoReturn  byte = 0x21
	MsgTypeTPNotification     byte = 0x22
	MsgTypeTPResponse         byte = 0xA0
	MsgTypeTPError            byte = 0xA1
)

// SD identifiers. A SOME/IP-SD message always uses this fixed identity.
const (
	SDServiceID uint16 = 0xFFFF
	SDMethodID  uint16 = 0x8000
	SDClientID  uint16 = 0x0000
)

// SD flags (Reboot flag and Unicast flag).
const (
	SDFlagReboot  byte = 0x80
	SDFlagUnicast byte = 0x40
)

var (
	// ErrShortMessage means fewer than HeaderSize bytes were supplied.
	ErrShortMessage = errors.New("someip: message shorter than 16 byte header")
	// ErrLengthTooSmall means the Length field is below BasePayloadSize.
	ErrLengthTooSmall = errors.New("someip: length field smaller than 8")
	// ErrLengthMismatch means the Length field does not match the actual
	// number of trailing bytes.
	ErrLengthMismatch = errors.New("someip: length field does not match payload size")
	// ErrProtocolVersion means the protocol version is not 0x01.
	ErrProtocolVersion = errors.New("someip: invalid protocol version")
	// ErrMessageType means the message type byte is not a known enumeration.
	ErrMessageType = errors.New("someip: invalid message type")
	// ErrReturnCode means the return code byte is not a known enumeration.
	ErrReturnCode = errors.New("someip: invalid return code")
	// ErrMessageTooLarge means a frame exceeds the Decoder size limit.
	ErrMessageTooLarge = errors.New("someip: message exceeds configured maximum size")
	// ErrDecoderError means Decoder.Next was called after a fatal decode error.
	ErrDecoderError = errors.New("someip: decoder is in error state, call Reset")
)

// Message is a decoded SOME/IP message. Payload aliases the input buffer for
// messages returned by Decoder.Next; see Decoder for ownership semantics.
type Message struct {
	ServiceID        uint16
	MethodID         uint16
	Length           uint32
	ClientID         uint16
	SessionID        uint16
	ProtocolVersion  byte
	InterfaceVersion byte
	MessageType      byte
	ReturnCode       byte
	Payload          []byte
}

// IsSD reports whether the message identity matches the SOME/IP-SD fixed
// identifiers.
func (m *Message) IsSD() bool {
	return m.ServiceID == SDServiceID && m.MethodID == SDMethodID
}

var validMessageType = [256]bool{
	MsgTypeRequest: true, MsgTypeRequestNoReturn: true, MsgTypeNotification: true,
	MsgTypeRequestAck: true, MsgTypeRequestNoReturnAck: true, MsgTypeNotificationAck: true,
	MsgTypeResponse: true, MsgTypeError: true, MsgTypeResponseAck: true, MsgTypeErrorAck: true,
	MsgTypeTPRequest: true, MsgTypeTPRequestNoReturn: true, MsgTypeTPNotification: true,
	MsgTypeTPResponse: true, MsgTypeTPError: true,
}

// validReturnCode covers the classic SOME/IP return codes 0x00..0x09.
var validReturnCode = [256]bool{
	0x00: true, 0x01: true, 0x02: true, 0x03: true, 0x04: true,
	0x05: true, 0x06: true, 0x07: true, 0x08: true, 0x09: true,
}

// UnmarshalBinary performs strict validation of a complete SOME/IP datagram.
// On success m.Payload aliases data; copy it if longer ownership is needed.
func (m *Message) UnmarshalBinary(data []byte) error {
	if len(data) < HeaderSize {
		return ErrShortMessage
	}
	length := binary.BigEndian.Uint32(data[4:8])
	if length < BasePayloadSize {
		return ErrLengthTooSmall
	}
	// Guard against 32-bit wraparound before the addition.
	if uint64(length)+8 > uint64(len(data)) {
		return ErrLengthMismatch
	}
	if uint64(length)+8 != uint64(len(data)) {
		return ErrLengthMismatch
	}
	proto := data[12]
	if proto != ProtocolVersion {
		return ErrProtocolVersion
	}
	iface := data[13]
	msgType := data[14]
	if !validMessageType[msgType] {
		return ErrMessageType
	}
	rc := data[15]
	if !validReturnCode[rc] {
		return ErrReturnCode
	}

	m.ServiceID = binary.BigEndian.Uint16(data[0:2])
	m.MethodID = binary.BigEndian.Uint16(data[2:4])
	m.Length = length
	m.ClientID = binary.BigEndian.Uint16(data[8:10])
	m.SessionID = binary.BigEndian.Uint16(data[10:12])
	m.ProtocolVersion = proto
	m.InterfaceVersion = iface
	m.MessageType = msgType
	m.ReturnCode = rc
	m.Payload = data[HeaderSize:]
	return nil
}

// AppendBinary appends the wire representation of m to dst. The Length field
// is computed from the payload and overrides m.Length. It returns an error if
// the message cannot be encoded within the 32-bit Length field.
func (m *Message) AppendBinary(dst []byte) ([]byte, error) {
	if uint64(len(m.Payload))+BasePayloadSize > uint64(^uint32(0)) {
		return nil, ErrMessageTooLarge
	}
	off := len(dst)
	out := append(dst, make([]byte, HeaderSize+len(m.Payload))...)
	binary.BigEndian.PutUint16(out[off+0:], m.ServiceID)
	binary.BigEndian.PutUint16(out[off+2:], m.MethodID)
	binary.BigEndian.PutUint32(out[off+4:], uint32(len(m.Payload)+BasePayloadSize))
	binary.BigEndian.PutUint16(out[off+8:], m.ClientID)
	binary.BigEndian.PutUint16(out[off+10:], m.SessionID)
	out[off+12] = m.ProtocolVersion
	out[off+13] = m.InterfaceVersion
	out[off+14] = m.MessageType
	out[off+15] = m.ReturnCode
	copy(out[off+HeaderSize:], m.Payload)
	return out, nil
}

// MarshalBinary returns the wire representation of m.
func (m *Message) MarshalBinary() ([]byte, error) {
	return m.AppendBinary(make([]byte, 0, HeaderSize+len(m.Payload)))
}

// Decoder reassembles a SOME/IP stream arriving over a stream transport such
// as TCP. It tolerates arbitrary segmentation: Write accepts any chunk size,
// including partial headers, and Next returns whole validated messages.
//
// Messages returned by Next are zero-copy views into the Decoder's internal
// buffer. A returned Message (including its Payload) stays valid until
// Reset is called; subsequent Write calls never overwrite buffered bytes
// because frames are consumed by reslicing. Copy a Message if it must outlive
// a Reset. A Decoder is not safe for concurrent use; give every goroutine its
// own Decoder.
type Decoder struct {
	buf    []byte
	maxLen uint32
	err    error
}

// NewDecoder creates a Decoder rejecting frames whose Length field exceeds
// maxSDU. Pass 0 to use MaxSDU.
func NewDecoder(maxSDU uint32) *Decoder {
	if maxSDU == 0 {
		maxSDU = MaxSDU
	}
	return &Decoder{buf: make([]byte, 0, 512), maxLen: maxSDU}
}

// Write appends stream bytes. It always returns len(p), nil and never returns
// an error for malformed protocol data; validation errors surface from Next.
func (d *Decoder) Write(p []byte) (int, error) {
	d.buf = append(d.buf, p...)
	return len(p), nil
}

// Reset clears all buffered data and any latched error.
func (d *Decoder) Reset() {
	d.buf = d.buf[:0]
	d.err = nil
}

// Buffered returns the number of undecoded bytes currently held.
func (d *Decoder) Buffered() int { return len(d.buf) }

// Next returns the next fully buffered, strictly validated message. It
// returns (nil, nil) when more stream bytes are needed. Any validation
// failure is latched: Next keeps returning the same error until Reset.
func (d *Decoder) Next() (*Message, error) {
	if d.err != nil {
		return nil, d.err
	}
	if len(d.buf) < 8 {
		return nil, nil
	}
	length := binary.BigEndian.Uint32(d.buf[4:8])
	if length > d.maxLen {
		d.err = ErrMessageTooLarge
		return nil, d.err
	}
	total := uint64(length) + 8
	if total > uint64(len(d.buf)) {
		if len(d.buf) < HeaderSize {
			// Header itself is still fragmented; the provisional length is
			// not trustworthy until all eight trailing header bytes arrive.
			return nil, nil
		}
		return nil, nil
	}
	frame := d.buf[:total]
	var msg Message
	if err := msg.UnmarshalBinary(frame); err != nil {
		d.err = err
		return nil, err
	}
	// Consume by reslicing so previously returned messages keep their bytes.
	d.buf = d.buf[total:]
	return &msg, nil
}

// WriteMessage writes the wire encoding of m to w in a single Write call so
// short writes cannot interleave frames.
func WriteMessage(w io.Writer, m *Message) error {
	buf := make([]byte, 0, HeaderSize+len(m.Payload))
	out, err := m.AppendBinary(buf)
	if err != nil {
		return err
	}
	_, err = w.Write(out)
	return err
}
