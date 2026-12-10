// Package hsrpv2 implements a streaming encoder/decoder for encapsulated
// HSRP v2 (Hot Standby Router Protocol version 2) advertisement streams.
//
// Wire format of a single HSRP v2 advertisement packet (fixed 15-octet
// header, then a virtual IP address, then TLVs):
//
//	offset 0    Version (=2)
//	offset 1    Opcode (0=Hello, 1=Coup, 2=Resign)
//	offset 2    State (0=Initial, 1=Learn, 2=Listen, 4=Speak, 8=Standby, 16=Active)
//	offset 3    IP Version (4 or 6)
//	offset 4-5  Group (big-endian, 0..4095)
//	offset 6-11 Identifier (6-octet sender id, typically a MAC address)
//	offset 12   Priority
//	offset 13   Hellotime
//	offset 14   Holdtime
//	offset 15   Virtual IP Address (4 octets for IPv4, 16 for IPv6)
//	then        zero or more TLVs
//
// Each TLV is a 1-octet type, a 1-octet value length, and the value:
//
//	type 1  Group State TLV,         length 4:  Version, Opcode, IP Version, State
//	type 2  Interface State TLV,     length 4:  Active Groups (2), Passive Groups (2)
//	type 3  Text Authentication TLV, length 8:  8-octet plaintext key
//	type 4  MD5 Authentication TLV,  length 18: Key ID (2), 16-octet digest
//
// On the wire, advertisements are carried inside a stream encapsulation:
// each packet is prefixed with a 2-octet big-endian length field holding
// the packet length (not including the prefix itself).
package hsrpv2

import (
	"errors"
	"net/netip"
)

// Protocol constants.
const (
	// Version is the HSRP protocol version implemented by this package.
	Version uint8 = 2

	// Opcodes.
	OpcodeHello  uint8 = 0
	OpcodeCoup   uint8 = 1
	OpcodeResign uint8 = 2

	// States (RFC 2281).
	StateInitial uint8 = 0
	StateLearn   uint8 = 1
	StateListen  uint8 = 2
	StateSpeak   uint8 = 4
	StateStandby uint8 = 8
	StateActive  uint8 = 16

	// Address families for the IP Version field.
	IPVersion4 uint8 = 4
	IPVersion6 uint8 = 6

	// MaxGroup is the largest valid HSRP v2 group number.
	MaxGroup = 4095
)

// TLV types.
const (
	TLVGroupState     TLVType = 1
	TLVInterfaceState TLVType = 2
	TLVTextAuth       TLVType = 3
	TLVMD5Auth        TLVType = 4
)

// Validation and framing errors returned by this package. Errors returned
// by Decode, Marshal and Decoder.Next wrap one of these sentinels; use
// errors.Is to match them.
var (
	ErrTruncated        = errors.New("hsrpv2: truncated packet")
	ErrInvalidVersion   = errors.New("hsrpv2: invalid version")
	ErrInvalidOpcode    = errors.New("hsrpv2: invalid opcode")
	ErrInvalidState     = errors.New("hsrpv2: invalid state")
	ErrInvalidIPVersion = errors.New("hsrpv2: invalid IP version")
	ErrGroupRange       = errors.New("hsrpv2: group number out of range")
	ErrUnknownTLVType   = errors.New("hsrpv2: unknown TLV type")
	ErrTLVLength        = errors.New("hsrpv2: TLV length invalid")
	ErrVirtualIP        = errors.New("hsrpv2: virtual IP does not match address family")
	ErrFrameLength      = errors.New("hsrpv2: invalid stream frame length")
	ErrBufferFull       = errors.New("hsrpv2: decoder buffer limit exceeded")
	ErrPacketTooLarge   = errors.New("hsrpv2: packet exceeds maximum frame size")
)

// TLVType identifies the kind of a TLV sub-item.
type TLVType uint8

func (t TLVType) valid() bool {
	return t >= TLVGroupState && t <= TLVMD5Auth
}

// valueLen returns the fixed value length of a TLV type, or -1 for an
// unknown type.
func (t TLVType) valueLen() int {
	switch t {
	case TLVGroupState:
		return 4
	case TLVInterfaceState:
		return 4
	case TLVTextAuth:
		return 8
	case TLVMD5Auth:
		return 18
	}
	return -1
}

// GroupState is the value of a Group State TLV (type 1).
type GroupState struct {
	Version   uint8
	Opcode    uint8
	IPVersion uint8
	State     uint8
}

// InterfaceState is the value of an Interface State TLV (type 2): the
// number of standby groups for which the sender is the active router and
// the number for which it is not.
type InterfaceState struct {
	ActiveGroups  uint16
	PassiveGroups uint16
}

// TextAuth is the value of a Text Authentication TLV (type 3).
type TextAuth struct {
	Key [8]byte
}

// MD5Auth is the value of an MD5 Authentication TLV (type 4).
type MD5Auth struct {
	KeyID  uint16
	Digest [16]byte
}

// TLV is a single typed sub-item of an advertisement. Value must hold the
// Go value type matching Type:
//
//	TLVGroupState     -> GroupState
//	TLVInterfaceState -> InterfaceState
//	TLVTextAuth       -> TextAuth
//	TLVMD5Auth        -> MD5Auth
type TLV struct {
	Type  TLVType
	Value any
}

// Frame is a decoded HSRP v2 advertisement.
type Frame struct {
	Version   uint8
	Opcode    uint8
	State     uint8
	IPVersion uint8
	Group     uint16
	// Identifier is the 6-octet sender identifier (typically a MAC address).
	Identifier [6]byte
	Priority   uint8
	Hellotime  uint8
	Holdtime   uint8
	// VirtualIP is the virtual IP address of the group. Its address family
	// must match IPVersion.
	VirtualIP netip.Addr
	// TLVs are the sub-items of the advertisement, in wire order.
	TLVs []TLV
}
