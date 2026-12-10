package ptpv2

import (
	"encoding/binary"
	"fmt"
)

const (
	// HeaderSize is the fixed IEEE 1588 common header size in octets.
	HeaderSize = 34

	// TimestampSize is the PTP 80-bit timestamp size: 48-bit seconds plus
	// 32-bit nanoseconds.
	TimestampSize = 10

	// PortIdentitySize is ClockIdentity (8) plus portNumber (2).
	PortIdentitySize = 10

	// AnnounceBodySize excludes the 34-octet common header and TLV suffix.
	AnnounceBodySize = 30

	// TLVHeaderSize is type (2) plus lengthField (2).
	TLVHeaderSize = 4

	// MaxWireLength is the largest value representable by messageLength.
	MaxWireLength = 65535

	// DefaultMaxMemory bounds retained stream bytes and parser scratch.
	DefaultMaxMemory = 4 << 20

	// PTPVersion2 is the versionPTP value used by IEEE 1588-2008 and
	// IEEE 1588-2019 (the latter encodes minorVersionPTP=1 in the high nibble).
	PTPVersion2 uint8 = 2

	MinorVersion2008 uint8 = 0
	MinorVersion2019 uint8 = 1
)

// MessageType is the low nibble of the first common-header octet.
type MessageType uint8

const (
	MessageSync             MessageType = 0x0
	MessageDelayReq         MessageType = 0x1
	MessagePdelayReq        MessageType = 0x2
	MessagePdelayResp       MessageType = 0x3
	MessageFollowUp         MessageType = 0x4
	MessageDelayResp        MessageType = 0x5
	MessagePdelayRespFollow MessageType = 0x6
	MessageAnnounce         MessageType = 0x7
	MessageSignaling        MessageType = 0xB
	MessageManagement       MessageType = 0xC
)

// String returns the canonical audit-facing PTP message name.
func (t MessageType) String() string {
	switch t {
	case MessageSync:
		return "Sync"
	case MessageDelayReq:
		return "Delay_Req"
	case MessagePdelayReq:
		return "Pdelay_Req"
	case MessagePdelayResp:
		return "Pdelay_Resp"
	case MessageFollowUp:
		return "Follow_Up"
	case MessageDelayResp:
		return "Delay_Resp"
	case MessagePdelayRespFollow:
		return "Pdelay_Resp_Follow_Up"
	case MessageAnnounce:
		return "Announce"
	case MessageSignaling:
		return "Signaling"
	case MessageManagement:
		return "Management"
	default:
		return fmt.Sprintf("Unknown(0x%x)", uint8(t))
	}
}

// MinimumTotalSize returns the smallest complete message size for the five
// message families supported by this package.
func (t MessageType) MinimumTotalSize() (int, bool) {
	switch t {
	case MessageSync, MessageDelayReq, MessageFollowUp:
		return HeaderSize + TimestampSize, true
	case MessageDelayResp:
		return HeaderSize + TimestampSize + PortIdentitySize, true
	case MessageAnnounce:
		return HeaderSize + AnnounceBodySize, true
	default:
		return 0, false
	}
}

// Timestamp is an 80-bit PTP timestamp. Seconds is stored in the lower
// 48 bits of the uint64; Nanoseconds is always in [0, 999_999_999] on valid
// wire input except that the decoder preserves the raw uint32 value.
type Timestamp struct {
	Seconds     uint64
	Nanoseconds uint32
}

func decodeTimestamp(b []byte) Timestamp {
	return Timestamp{
		Seconds: uint64(b[0])<<40 |
			uint64(b[1])<<32 |
			uint64(b[2])<<24 |
			uint64(b[3])<<16 |
			uint64(b[4])<<8 |
			uint64(b[5]),
		Nanoseconds: binary.BigEndian.Uint32(b[6:10]),
	}
}

func appendTimestamp(dst []byte, value Timestamp) []byte {
	var encoded [TimestampSize]byte
	encoded[0] = byte(value.Seconds >> 40)
	encoded[1] = byte(value.Seconds >> 32)
	encoded[2] = byte(value.Seconds >> 24)
	encoded[3] = byte(value.Seconds >> 16)
	encoded[4] = byte(value.Seconds >> 8)
	encoded[5] = byte(value.Seconds)
	binary.BigEndian.PutUint32(encoded[6:10], value.Nanoseconds)
	return append(dst, encoded[:]...)
}

// ValidNanoseconds reports whether the nanosecond field is in its canonical
// range. Decoding does not reject out-of-range values because audit logs may
// need to preserve malformed timing evidence; strict gateways can inspect it.
func (t Timestamp) ValidNanoseconds() bool {
	return t.Nanoseconds < 1_000_000_000
}

// ClockIdentity is an EUI-64 style PTP clock identity.
type ClockIdentity [8]byte

// String renders the identity as colon-separated hexadecimal octets.
func (c ClockIdentity) String() string {
	return fmt.Sprintf("%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
		c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7])
}

// PortIdentity identifies a clock port.
type PortIdentity struct {
	ClockIdentity ClockIdentity
	PortNumber    uint16
}

func decodePortIdentity(b []byte) PortIdentity {
	var identity PortIdentity
	copy(identity.ClockIdentity[:], b[0:8])
	identity.PortNumber = binary.BigEndian.Uint16(b[8:10])
	return identity
}

func appendPortIdentity(dst []byte, identity PortIdentity) []byte {
	var encoded [PortIdentitySize]byte
	copy(encoded[0:8], identity.ClockIdentity[:])
	binary.BigEndian.PutUint16(encoded[8:10], identity.PortNumber)
	return append(dst, encoded[:]...)
}

// String renders clock identity and port number, e.g.
// "00:11:22:33:44:55:66:77:1".
func (p PortIdentity) String() string {
	return fmt.Sprintf("%s:%d", p.ClockIdentity, p.PortNumber)
}

// Header contains every common-header field. Reserved arrays and the raw
// correction field are retained so round-trip encoding is byte-exact.
type Header struct {
	TransportSpecific  uint8
	Type               MessageType
	Version            uint8
	MinorVersion       uint8
	MessageLength      uint16
	DomainNumber       uint8
	ReservedOctet5     uint8
	Flags              uint16
	CorrectionField    int64
	Reserved16         [4]byte
	SourcePort         PortIdentity
	SequenceID         uint16
	ControlField       uint8
	LogMessageInterval int8
}

// VersionByte returns the on-wire second octet.
func (h Header) VersionByte() byte {
	return byte(h.MinorVersion<<4) | h.Version
}

// ClockQuality is the four-octet grandmaster clock quality tuple.
type ClockQuality struct {
	ClockClass              uint8
	ClockAccuracy           uint8
	OffsetScaledLogVariance uint16
}

func decodeClockQuality(b []byte) ClockQuality {
	return ClockQuality{
		ClockClass:              b[0],
		ClockAccuracy:           b[1],
		OffsetScaledLogVariance: binary.BigEndian.Uint16(b[2:4]),
	}
}

func appendClockQuality(dst []byte, quality ClockQuality) []byte {
	return append(dst,
		quality.ClockClass,
		quality.ClockAccuracy,
		byte(quality.OffsetScaledLogVariance>>8),
		byte(quality.OffsetScaledLogVariance),
	)
}

// AnnounceBody is the fixed 30-octet Announce message body.
type AnnounceBody struct {
	OriginTimestamp      Timestamp
	CurrentUTCOffset     int16
	Reserved             uint8
	GrandmasterPriority1 uint8
	ClockQuality         ClockQuality
	GrandmasterPriority2 uint8
	GrandmasterIdentity  ClockIdentity
	StepsRemoved         uint16
	TimeSource           uint8
}

func decodeAnnounceBody(b []byte) AnnounceBody {
	body := AnnounceBody{
		OriginTimestamp:      decodeTimestamp(b[0:10]),
		CurrentUTCOffset:     int16(binary.BigEndian.Uint16(b[10:12])),
		Reserved:             b[12],
		GrandmasterPriority1: b[13],
		ClockQuality:         decodeClockQuality(b[14:18]),
		GrandmasterPriority2: b[18],
		StepsRemoved:         binary.BigEndian.Uint16(b[27:29]),
		TimeSource:           b[29],
	}
	copy(body.GrandmasterIdentity[:], b[19:27])
	return body
}

func appendAnnounceBody(dst []byte, body AnnounceBody) []byte {
	dst = appendTimestamp(dst, body.OriginTimestamp)
	var scalar [2]byte
	binary.BigEndian.PutUint16(scalar[:], uint16(body.CurrentUTCOffset))
	dst = append(dst, scalar[0], scalar[1])
	dst = append(dst, body.Reserved, body.GrandmasterPriority1)
	dst = appendClockQuality(dst, body.ClockQuality)
	dst = append(dst, body.GrandmasterPriority2)
	dst = append(dst, body.GrandmasterIdentity[:]...)
	binary.BigEndian.PutUint16(scalar[:], body.StepsRemoved)
	dst = append(dst, scalar[0], scalar[1], body.TimeSource)
	return dst
}

// TLV is one decoded Type-Length-Value suffix entry. Value is an owned copy.
type TLV struct {
	Type  uint16
	Value []byte
}

// Size returns the complete on-wire TLV size including its four-octet header.
func (t TLV) Size() int {
	return TLVHeaderSize + len(t.Value)
}

// Message is a decoded PTPv2 message. Semantic timestamp fields are populated
// according to Header.Type:
//
//   - Sync and Delay_Req: OriginTimestamp
//   - Follow_Up: PreciseOriginTimestamp
//   - Delay_Resp: ReceiveTimestamp and RequestingPortIdentity
//   - Announce: Announce
type Message struct {
	Header                 Header
	OriginTimestamp        Timestamp
	PreciseOriginTimestamp Timestamp
	ReceiveTimestamp       Timestamp
	RequestingPortIdentity PortIdentity
	Announce               AnnounceBody
	TLVs                   []TLV
}

// NewMessage returns a message with a valid PTPv2.0 header and the requested
// supported type. All mutable identity/timestamp fields remain zero.
func NewMessage(messageType MessageType) *Message {
	return &Message{
		Header: Header{
			Type:         messageType,
			Version:      PTPVersion2,
			MinorVersion: MinorVersion2008,
		},
	}
}
