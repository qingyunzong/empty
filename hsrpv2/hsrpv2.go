// Package hsrpv2 implements a strict encoder and decoder for Cisco HSRP
// version 2 (Version 2 TLV format) UDP multicast control datagrams.
//
// The decoder validates the complete TLV chain: every two-byte
// Type-Length header must be in-range, the Length covers the exact number
// of bytes remaining in the datagram, the fixed-length Group State TLV
// (40 bytes) must be present exactly once and first, and Text/MD5
// Authentication TLVs must match their fixed wire sizes. All reserved and
// padding bytes are checked, the IP family identifier supplied by the
// caller is cross-checked against the virtual IP address carried in the
// Group State TLV, and HoldTime must be strictly greater than HelloTime.
//
// All parsing is bounds-checked, so arbitrarily fragmented or malformed
// input is rejected with an error instead of panicking. The package keeps
// no mutable global state and is safe for concurrent use. A successfully
// parsed datagram always re-encodes to the exact bytes it was parsed from.
//
// Wire layout (all multi-byte integers are big-endian):
//
//	Common header, 6 bytes
//	  0: Version (must be 2)
//	  1: Opcode (0=Hello, 1=Coup, 2=Resign)
//	  2: State  (0=Initial, 1=Learn, 2=Listen, 3=Speak, 4=Standby, 5=Active)
//	  3: Group ID
//	  4: TTL / Hop Count
//	  5: Reserved (must be 0)
//
//	TLV header, 2 bytes
//	  0: Type
//	  1: Length, total TLV size in bytes including this 2-byte header
//
//	Group State TLV, Type 1, Length 40 (38-byte value)
//	   0:4  HelloTime (uint32, milliseconds)
//	   4:8  HoldTime  (uint32, milliseconds)
//	   8    Priority
//	   9    Group ID (must match the common header)
//	  10    Reserved (must be 0)
//	  11    Unused   (must be 0)
//	  12:28 Virtual IP, 16 bytes (IPv4 in the first 4 bytes, rest zero)
//	  28:38 Reserved padding, 10 bytes (must be 0)
//
//	Text Authentication TLV, Type 2, Length 10 (8-byte zero-padded secret)
//
//	MD5 Authentication TLV, Type 3, Length 36 (34-byte value)
//	   0    Algorithm Type (must be 2 = MD5)
//	   1    Flags
//	  2:4   Hash Offset (uint16)
//	   4    Key ID
//	  5:14  Reserved, 9 bytes (must be 0)
//	 14:18  Source IP Address
//	 18:34  Message Digest, 16 bytes
package hsrpv2

import "errors"

// Well-known HSRP version 2 UDP multicast ports. The receive socket port
// determines the IP family that must be passed to Parse.
const (
	PortIPv4 = 1985
	PortIPv6 = 2029
)

// Protocol and wire-size constants.
const (
	Version2 = 2

	HeaderLen    = 6
	TLVHeaderLen = 2

	GroupStateTLVLen = 40
	TextAuthTLVLen   = 10
	Md5AuthTLVLen    = 36

	// MinPacketLen is a header plus the mandatory Group State TLV.
	MinPacketLen = HeaderLen + GroupStateTLVLen
	// MaxPacketLen is a header, the Group State TLV and one MD5 TLV.
	// Text and MD5 authentication are mutually exclusive.
	MaxPacketLen = HeaderLen + GroupStateTLVLen + Md5AuthTLVLen
)

// Family identifies the IP version of the transport the datagram was
// received on. It is an explicit decoder input rather than a wire byte so
// that IPv4/IPv6 identifier mismatch cannot be spoofed by the sender.
type Family uint8

const (
	FamilyIPv4 Family = 4
	FamilyIPv6 Family = 6
)

// Opcode values for the common header.
type Opcode uint8

const (
	OpHello  Opcode = 0
	OpCoup   Opcode = 1
	OpResign Opcode = 2
)

func (o Opcode) valid() bool { return o <= OpResign }

// State values for the common header.
type State uint8

const (
	StateInitial State = 0
	StateLearn   State = 1
	StateListen  State = 2
	StateSpeak   State = 3
	StateStandby State = 4
	StateActive  State = 5
)

func (s State) valid() bool { return s <= StateActive }

// TLVType values.
type TLVType uint8

const (
	TLVGroupState TLVType = 1
	TLVTextAuth   TLVType = 2
	TLVMd5Auth    TLVType = 3
)

// MD5Algorithm is the only Algorithm Type value permitted in an MD5
// Authentication TLV.
const MD5Algorithm uint8 = 2

// Sentinel errors. All parse/encode failures wrap one of these, so callers
// can use errors.Is for policy decisions such as dropping the datagram.
var (
	ErrFamily          = errors.New("hsrpv2: invalid IP family identifier")
	ErrShortPacket     = errors.New("hsrpv2: packet shorter than common header")
	ErrPacketTooLong   = errors.New("hsrpv2: packet exceeds maximum legal size")
	ErrVersion         = errors.New("hsrpv2: unsupported protocol version")
	ErrOpcode          = errors.New("hsrpv2: invalid opcode")
	ErrState           = errors.New("hsrpv2: invalid router state")
	ErrReserved        = errors.New("hsrpv2: reserved field is non-zero")
	ErrTLVTruncated    = errors.New("hsrpv2: TLV length exceeds remaining datagram bytes")
	ErrTLVLength       = errors.New("hsrpv2: illegal TLV length")
	ErrUnknownTLV      = errors.New("hsrpv2: unknown TLV type")
	ErrTLVOrder        = errors.New("hsrpv2: TLV chain ordering violation")
	ErrMissingGroup    = errors.New("hsrpv2: missing Group State TLV")
	ErrDuplicateTLV    = errors.New("hsrpv2: duplicate TLV")
	ErrAuthentication  = errors.New("hsrpv2: malformed authentication TLV")
	ErrGroupIDMismatch = errors.New("hsrpv2: group ID mismatch between header and Group State TLV")
	ErrTimer           = errors.New("hsrpv2: invalid HelloTime/HoldTime relationship")
	ErrVirtualIP       = errors.New("hsrpv2: virtual IP address does not match IP family")
	ErrTrailingBytes   = errors.New("hsrpv2: unparseable trailing bytes after TLV chain")
)

// GroupState is the decoded body of the Group State TLV.
type GroupState struct {
	HelloTime uint32
	HoldTime  uint32
	Priority  uint8
	GroupID   uint8
	// VirtualIP holds the 16-byte virtual IP field. For FamilyIPv4 the
	// address occupies VirtualIP[0:4] and VirtualIP[4:16] must be zero.
	VirtualIP [16]byte
}

// TextAuth is the decoded body of the Text Authentication TLV. The secret
// is the fixed 8-byte zero-padded clear-text key.
type TextAuth struct {
	Secret [8]byte
}

// MD5Auth is the decoded body of the MD5 Authentication TLV.
type MD5Auth struct {
	Flags      uint8
	HashOffset uint16
	KeyID      uint8
	SourceIP   [4]byte
	Digest     [16]byte
}

// Packet is a decoded or encodable HSRP version 2 datagram. At most one of
// TextAuth and MD5Auth may be non-nil.
type Packet struct {
	Family  Family
	Opcode  Opcode
	State   State
	GroupID uint8
	TTL     uint8

	Group GroupState

	TextAuth *TextAuth
	MD5Auth  *MD5Auth
}
