// Package lspping implements encoding, decoding and strict validation of
// MPLS LSP Ping (RFC 8029) UDP echo request and echo reply messages.
//
// The decoder validates the echo common header (Version, Message Type,
// Reply Mode), walks the TLV list with 4-octet alignment padding checks,
// and fully parses the Target FEC Stack TLV verifying that every embedded
// sub-TLV's declared length stays within the enclosing TLV boundary and
// that sub-TLVs exactly close the outer TLV value.
//
// All Decode paths are safe for concurrent use and never panic on
// malformed or malicious input.
package lspping

import (
	"encoding/binary"
	"errors"
	"fmt"
)

// HeaderLen is the size in octets of the MPLS echo common header
// (RFC 8029, Section 3).
const HeaderLen = 36

// Version is the only valid value of the Version Number field.
const Version uint16 = 1

// MessageType identifies an MPLS echo message (RFC 8029, Section 3).
type MessageType uint8

const (
	MessageTypeEchoRequest MessageType = 1
	MessageTypeEchoReply   MessageType = 2
)

// Valid reports whether t is a Message Type assigned by RFC 8029.
func (t MessageType) Valid() bool {
	return t == MessageTypeEchoRequest || t == MessageTypeEchoReply
}

// ReplyMode selects how an echo reply is returned (RFC 8029, Section 3).
type ReplyMode uint8

const (
	ReplyModeDoNotReply         ReplyMode = 1
	ReplyModeUDP                ReplyMode = 2
	ReplyModeUDPRouterAlert     ReplyMode = 3
	ReplyModeApplicationControl ReplyMode = 4
)

// Valid reports whether m is a Reply mode assigned by RFC 8029.
func (m ReplyMode) Valid() bool {
	return m >= ReplyModeDoNotReply && m <= ReplyModeApplicationControl
}

// Well-known TLV types carried after the common header.
const (
	TLVTypeTargetFECStack uint16 = 1
	TLVTypePad            uint16 = 3
)

// Sentinel errors returned by Decode and Marshal. Use errors.Is to match.
var (
	ErrTruncatedHeader   = errors.New("lspping: truncated echo common header")
	ErrBadVersion        = errors.New("lspping: version number is not 1")
	ErrBadMessageType    = errors.New("lspping: message type out of range")
	ErrBadReplyMode      = errors.New("lspping: reply mode out of range")
	ErrTruncatedTLV      = errors.New("lspping: truncated TLV header")
	ErrTLVOverflow       = errors.New("lspping: TLV length exceeds remaining message")
	ErrTLVPadTruncated   = errors.New("lspping: TLV alignment padding exceeds message")
	ErrNonZeroPadding    = errors.New("lspping: non-zero alignment padding")
	ErrMissingFECStack   = errors.New("lspping: echo request without Target FEC Stack TLV")
	ErrTruncatedSubTLV   = errors.New("lspping: truncated FEC sub-TLV header")
	ErrSubTLVOverflow    = errors.New("lspping: FEC sub-TLV length overflows Target FEC Stack TLV")
	ErrSubTLVPadOverflow = errors.New("lspping: FEC sub-TLV padding overflows Target FEC Stack TLV")
)

// Header is the MPLS echo common header (RFC 8029, Section 3).
type Header struct {
	GlobalFlags       uint16
	MessageType       MessageType
	ReplyMode         ReplyMode
	ReturnCode        uint8
	ReturnSubcode     uint8
	SenderHandle      uint32
	SequenceNumber    uint32
	TimestampSentSec  uint32
	TimestampSentFrac uint32
	TimestampRecvSec  uint32
	TimestampRecvFrac uint32
	Nonce             uint32
}

// TLV is a single type-length-value object following the common header.
// Value aliases the input buffer passed to Decode; it is never retained
// beyond the lifetime the caller guarantees for that buffer.
type TLV struct {
	Type  uint16
	Value []byte
}

// Message is a decoded MPLS LSP Ping echo request or reply.
type Message struct {
	Header
	// FECStack is the parsed content of the Target FEC Stack TLV.
	FECStack []FEC
	// TLVs holds every TLV in wire order, including the Target FEC
	// Stack TLV itself.
	TLVs []TLV

	// Inline backing stores keep the common case (a handful of TLVs and
	// FECs) allocation-free beyond the Message itself. When a message
	// carries more, FECStack and TLVs transparently switch to
	// heap-allocated slices.
	fecInline [4]FEC
	tlvInline [4]TLV
}

// Decoder validates and decodes LSP Ping messages. The zero value is
// ready to use. Decoder is safe for concurrent use because it holds no
// mutable state after construction.
type Decoder struct {
	// StrictPadding additionally requires every alignment padding octet
	// (TLV and sub-TLV) to be zero. RFC 8029 only requires receivers to
	// ignore padding, so the default is false.
	StrictPadding bool
}

// Decode parses and validates one LSP Ping message from b, which must
// hold exactly one UDP payload. It never panics on malformed input.
func Decode(b []byte) (*Message, error) {
	return Decoder{}.Decode(b)
}

// Decode parses and validates one LSP Ping message from b.
func (d Decoder) Decode(b []byte) (*Message, error) {
	if len(b) < HeaderLen {
		return nil, fmt.Errorf("%w: got %d octets, need %d", ErrTruncatedHeader, len(b), HeaderLen)
	}
	if v := binary.BigEndian.Uint16(b[0:2]); v != Version {
		return nil, fmt.Errorf("%w: got %d", ErrBadVersion, v)
	}
	msg := &Message{
		Header: Header{
			GlobalFlags:       binary.BigEndian.Uint16(b[2:4]),
			MessageType:       MessageType(b[4]),
			ReplyMode:         ReplyMode(b[5]),
			ReturnCode:        b[6],
			ReturnSubcode:     b[7],
			SenderHandle:      binary.BigEndian.Uint32(b[8:12]),
			SequenceNumber:    binary.BigEndian.Uint32(b[12:16]),
			TimestampSentSec:  binary.BigEndian.Uint32(b[16:20]),
			TimestampSentFrac: binary.BigEndian.Uint32(b[20:24]),
			TimestampRecvSec:  binary.BigEndian.Uint32(b[24:28]),
			TimestampRecvFrac: binary.BigEndian.Uint32(b[28:32]),
			Nonce:             binary.BigEndian.Uint32(b[32:36]),
		},
	}
	if !msg.MessageType.Valid() {
		return nil, fmt.Errorf("%w: got %d", ErrBadMessageType, msg.MessageType)
	}
	if !msg.ReplyMode.Valid() {
		return nil, fmt.Errorf("%w: got %d", ErrBadReplyMode, msg.ReplyMode)
	}

	var fecStack []FEC
	fecStore := msg.fecInline[:0]
	tlvs := msg.tlvInline[:0]
	off := HeaderLen
	for off < len(b) {
		if len(b)-off < 4 {
			return nil, fmt.Errorf("%w: %d trailing octet(s) at offset %d", ErrTruncatedTLV, len(b)-off, off)
		}
		typ := binary.BigEndian.Uint16(b[off : off+2])
		l := int(binary.BigEndian.Uint16(b[off+2 : off+4]))
		off += 4
		if l > len(b)-off {
			return nil, fmt.Errorf("%w: type %d declares %d octets with %d remaining",
				ErrTLVOverflow, typ, l, len(b)-off)
		}
		val := b[off : off+l]
		pad := pad4(l)
		if pad > len(b)-off-l {
			return nil, fmt.Errorf("%w: type %d needs %d pad octet(s) with %d remaining",
				ErrTLVPadTruncated, typ, pad, len(b)-off-l)
		}
		if d.StrictPadding && !isZero(b[off+l:off+l+pad]) {
			return nil, fmt.Errorf("%w: TLV type %d", ErrNonZeroPadding, typ)
		}
		off += l + pad

		if typ == TLVTypeTargetFECStack && fecStack == nil {
			f, rest, err := d.decodeFECStack(val, fecStore)
			if err != nil {
				return nil, err
			}
			fecStack = f
			fecStore = rest[:0]
		}
		tlvs = append(tlvs, TLV{Type: typ, Value: val})
	}

	if msg.MessageType == MessageTypeEchoRequest && fecStack == nil {
		return nil, ErrMissingFECStack
	}
	msg.FECStack = fecStack
	msg.TLVs = tlvs
	return msg, nil
}

// decodeFECStack parses the value of a Target FEC Stack TLV, verifying
// that each embedded sub-TLV's declared length and alignment padding
// stay inside the outer TLV value and that the sub-TLVs close the outer
// boundary exactly.
//
// store provides the initial backing array for the result; the returned
// rest slice is the unused remainder of store for reuse by the caller.
func (d Decoder) decodeFECStack(val []byte, store []FEC) (fecs, rest []FEC, err error) {
	fecs = store
	off := 0
	for off < len(val) {
		if len(val)-off < 4 {
			return nil, nil, fmt.Errorf("%w: %d trailing octet(s) at sub-TLV offset %d",
				ErrTruncatedSubTLV, len(val)-off, off)
		}
		typ := binary.BigEndian.Uint16(val[off : off+2])
		l := int(binary.BigEndian.Uint16(val[off+2 : off+4]))
		off += 4
		if l > len(val)-off {
			return nil, nil, fmt.Errorf("%w: sub-TLV type %d declares %d octets with %d remaining in outer TLV",
				ErrSubTLVOverflow, typ, l, len(val)-off)
		}
		sub := val[off : off+l]
		pad := pad4(l)
		if pad > len(val)-off-l {
			return nil, nil, fmt.Errorf("%w: sub-TLV type %d needs %d pad octet(s) with %d remaining",
				ErrSubTLVPadOverflow, typ, pad, len(val)-off-l)
		}
		if d.StrictPadding && !isZero(val[off+l:off+l+pad]) {
			return nil, nil, fmt.Errorf("%w: FEC sub-TLV type %d", ErrNonZeroPadding, typ)
		}
		f, err := parseFEC(typ, sub)
		if err != nil {
			return nil, nil, err
		}
		fecs = append(fecs, f)
		off += l + pad
	}
	return fecs, fecs[len(fecs):cap(fecs)], nil
}

// Marshal encodes m into a wire-format UDP payload, validating the
// header fields and every FEC before writing.
func (m *Message) Marshal() ([]byte, error) {
	if !m.MessageType.Valid() {
		return nil, fmt.Errorf("%w: got %d", ErrBadMessageType, m.MessageType)
	}
	if !m.ReplyMode.Valid() {
		return nil, fmt.Errorf("%w: got %d", ErrBadReplyMode, m.ReplyMode)
	}
	if m.MessageType == MessageTypeEchoRequest && len(m.FECStack) == 0 {
		return nil, ErrMissingFECStack
	}

	size := HeaderLen
	fecLen := 0
	for i := range m.FECStack {
		l, err := fecValueLen(&m.FECStack[i])
		if err != nil {
			return nil, err
		}
		fecLen += 4 + l + pad4(l)
	}
	size += 4 + fecLen // Target FEC Stack TLV
	for _, t := range m.TLVs {
		if t.Type == TLVTypeTargetFECStack {
			continue // rebuilt from FECStack
		}
		if len(t.Value) > 0xffff {
			return nil, fmt.Errorf("%w: type %d declares %d octets", ErrTLVOverflow, t.Type, len(t.Value))
		}
		size += 4 + len(t.Value) + pad4(len(t.Value))
	}

	out := make([]byte, size)
	binary.BigEndian.PutUint16(out[0:2], Version)
	binary.BigEndian.PutUint16(out[2:4], m.GlobalFlags)
	out[4] = byte(m.MessageType)
	out[5] = byte(m.ReplyMode)
	out[6] = m.ReturnCode
	out[7] = m.ReturnSubcode
	binary.BigEndian.PutUint32(out[8:12], m.SenderHandle)
	binary.BigEndian.PutUint32(out[12:16], m.SequenceNumber)
	binary.BigEndian.PutUint32(out[16:20], m.TimestampSentSec)
	binary.BigEndian.PutUint32(out[20:24], m.TimestampSentFrac)
	binary.BigEndian.PutUint32(out[24:28], m.TimestampRecvSec)
	binary.BigEndian.PutUint32(out[28:32], m.TimestampRecvFrac)
	binary.BigEndian.PutUint32(out[32:36], m.Nonce)

	off := HeaderLen
	binary.BigEndian.PutUint16(out[off:off+2], TLVTypeTargetFECStack)
	binary.BigEndian.PutUint16(out[off+2:off+4], uint16(fecLen))
	off += 4
	for i := range m.FECStack {
		n, err := marshalFEC(out[off:], &m.FECStack[i])
		if err != nil {
			return nil, err
		}
		off += n
	}
	for _, t := range m.TLVs {
		if t.Type == TLVTypeTargetFECStack {
			continue
		}
		binary.BigEndian.PutUint16(out[off:off+2], t.Type)
		binary.BigEndian.PutUint16(out[off+2:off+4], uint16(len(t.Value)))
		off += 4
		copy(out[off:], t.Value)
		off += len(t.Value) + pad4(len(t.Value)) // padding stays zero
	}
	return out, nil
}

// pad4 returns the number of padding octets needed to align a value of
// n octets to a 4-octet boundary.
func pad4(n int) int {
	return (4 - n&3) & 3
}

func isZero(b []byte) bool {
	for _, c := range b {
		if c != 0 {
			return false
		}
	}
	return true
}
