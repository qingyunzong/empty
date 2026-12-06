package stun

// MagicCookie is the fixed 32-bit magic cookie carried by every STUN
// message (RFC 8489 §6).
const MagicCookie uint32 = 0x2112A442

// HeaderSize is the size in bytes of the fixed STUN message header.
const HeaderSize = 20

// FingerprintXOR is the constant XORed into the CRC-32 used by FINGERPRINT.
const FingerprintXOR uint32 = 0x5354554E

// Method values (RFC 8489 §18.1 and RFC 8656 §13).
const (
	MethodBinding          uint16 = 0x001
	MethodAllocate         uint16 = 0x003
	MethodRefresh          uint16 = 0x004
	MethodSend             uint16 = 0x006
	MethodData             uint16 = 0x007
	MethodCreatePermission uint16 = 0x008
	MethodChannelBind      uint16 = 0x009
)

// Class values (RFC 8489 §5).
const (
	ClassRequest       uint16 = 0x00
	ClassIndication    uint16 = 0x01
	ClassSuccess       uint16 = 0x02
	ClassErrorResponse uint16 = 0x03
)

// Comprehension-required / comprehension-optional attribute type boundary.
const (
	AttrOptionalFlag uint16 = 0x8000
)

// Attribute types (RFC 8489 §18.2 and RFC 8656 §14).
const (
	AttrMappedAddress      uint16 = 0x0001
	AttrUsername           uint16 = 0x0006
	AttrMessageIntegrity   uint16 = 0x0008
	AttrErrorCode          uint16 = 0x0009
	AttrUnknownAttributes  uint16 = 0x000A
	AttrChannelNumber      uint16 = 0x000C
	AttrLifetime           uint16 = 0x000D
	AttrXORPeerAddress     uint16 = 0x0012
	AttrData               uint16 = 0x0013
	AttrRealm              uint16 = 0x0014
	AttrNonce              uint16 = 0x0015
	AttrXORRelayedAddress  uint16 = 0x0016
	AttrEvenPort           uint16 = 0x0018
	AttrRequestedTransport uint16 = 0x0019
	AttrFingerprint        uint16 = 0x8028
	AttrReservationToken   uint16 = 0x0022
	AttrXORMappedAddress   uint16 = 0x0020
)

// Lifetimes (seconds) mandated by RFC 8656.
const (
	PermissionLifetimeSecs = 300
	ChannelLifetimeSecs    = 600
	DefaultLifetimeSecs    = 600
	MaxLifetimeSecs        = 3600
)

// Channel number range (RFC 8656 §11).
const (
	MinChannelNumber uint16 = 0x4000
	MaxChannelNumber uint16 = 0x7FFF
)

// Protocol families used inside MAPPED-ADDRESS style attributes.
const (
	FamilyIPv4 byte = 0x01
	FamilyIPv6 byte = 0x02
)

// UDP transport value for REQUESTED-TRANSPORT.
const RequestedTransportUDP byte = 17
