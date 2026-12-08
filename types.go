package ospfv3

import "fmt"

const (
	// Version is the only OSPF version accepted by this package.
	Version = 3

	// HeaderLen is the fixed OSPFv3 packet header size.
	HeaderLen = 16
	// LSAHeaderLen is the fixed OSPFv3 LSA header size.
	LSAHeaderLen = 20

	// MaxAge is the maximum LS age in seconds (MaxAge in RFC 5340).
	MaxAge = 3600

	// MaxPacketLen is the largest representable OSPFv3 packet.
	MaxPacketLen = 0xffff
	// MaxLSALen is the largest representable LSA.
	MaxLSALen = 0xffff
	// MinLSALen is the fixed LSA header size.
	MinLSALen = LSAHeaderLen
)

// PacketType identifies one of the five OSPFv3 packet types.
type PacketType uint8

const (
	PacketHello                   PacketType = 1
	PacketDatabaseDescription     PacketType = 2
	PacketLinkStateRequest        PacketType = 3
	PacketLinkStateUpdate         PacketType = 4
	PacketLinkStateAcknowledgment PacketType = 5

	// Common short aliases.
	PacketDD           = PacketDatabaseDescription
	PacketLSR          = PacketLinkStateRequest
	PacketLSU          = PacketLinkStateUpdate
	PacketLSAck        = PacketLinkStateAcknowledgment
	PacketLinkStateAck = PacketLinkStateAcknowledgment
)

func (t PacketType) String() string {
	switch t {
	case PacketHello:
		return "Hello"
	case PacketDatabaseDescription:
		return "DatabaseDescription"
	case PacketLinkStateRequest:
		return "LinkStateRequest"
	case PacketLinkStateUpdate:
		return "LinkStateUpdate"
	case PacketLinkStateAcknowledgment:
		return "LinkStateAcknowledgment"
	default:
		return fmt.Sprintf("PacketType(%d)", uint8(t))
	}
}

func (t PacketType) valid() bool {
	return t >= PacketHello && t <= PacketLinkStateAcknowledgment
}

// LSAType is the 16-bit OSPFv3 Link State Advertisement type. The upper
// three bits carry the U (unknown) flag and the flooding scope; the low
// 13 bits carry the LSA function code.
type LSAType uint16

const (
	LSATypeRouter          LSAType = 0x2001
	LSATypeNetwork         LSAType = 0x2002
	LSATypeInterAreaRouter LSAType = 0x2003
	LSATypeInterAreaPrefix LSAType = 0x2004
	LSATypeASExternal      LSAType = 0x4005
	LSATypeGroupMembership LSAType = 0x2006
	LSATypeNSSAExternal    LSAType = 0x2007
	LSATypeLinkLocal       LSAType = 0x0008
	LSATypeIntraAreaPrefix LSAType = 0x2009
)

// Short aliases used by some callers.
const (
	LSTypeRouter          = LSATypeRouter
	LSTypeNetwork         = LSATypeNetwork
	LSTypeInterAreaRouter = LSATypeInterAreaRouter
	LSTypeInterAreaPrefix = LSATypeInterAreaPrefix
	LSTypeASExternal      = LSATypeASExternal
	LSTypeNSSAExternal    = LSATypeNSSAExternal
	LSTypeLinkLocal       = LSATypeLinkLocal
	LSTypeIntraAreaPrefix = LSATypeIntraAreaPrefix
)

// LSA function codes, independent of the U and scope bits.
const (
	LSAFunctionRouter          uint16 = 1
	LSAFunctionNetwork         uint16 = 2
	LSAFunctionInterAreaRouter uint16 = 3
	LSAFunctionInterAreaPrefix uint16 = 4
	LSAFunctionASExternal      uint16 = 5
	LSAFunctionGroupMembership uint16 = 6
	LSAFunctionNSSAExternal    uint16 = 7
	LSAFunctionLinkLocal       uint16 = 8
	LSAFunctionIntraAreaPrefix uint16 = 9
)

const (
	lsaUnknownBit   = uint16(0x8000)
	lsaScopeMask    = uint16(0x6000)
	lsaFunctionMask = uint16(0x1fff)
)

// FloodingScope is encoded in bits 13 and 14 of the LS type.
type FloodingScope uint8

const (
	ScopeLinkLocal FloodingScope = 0
	ScopeArea      FloodingScope = 1
	ScopeAS        FloodingScope = 2
	ScopeReserved  FloodingScope = 3
)

func (s FloodingScope) String() string {
	switch s {
	case ScopeLinkLocal:
		return "link-local"
	case ScopeArea:
		return "area"
	case ScopeAS:
		return "AS"
	default:
		return "reserved"
	}
}

func (t LSAType) FunctionCode() uint16 { return uint16(t) & lsaFunctionMask }
func (t LSAType) Scope() FloodingScope {
	return FloodingScope((uint16(t) & lsaScopeMask) >> 13)
}
func (t LSAType) UnknownBit() bool { return uint16(t)&lsaUnknownBit != 0 }
func (t LSAType) valid() bool {
	return t.FunctionCode() != 0 && t.Scope() != ScopeReserved
}

func (t LSAType) String() string {
	switch t.FunctionCode() {
	case LSAFunctionRouter:
		return "Router"
	case LSAFunctionNetwork:
		return "Network"
	case LSAFunctionInterAreaRouter:
		return "InterAreaRouter"
	case LSAFunctionInterAreaPrefix:
		return "InterAreaPrefix"
	case LSAFunctionASExternal:
		return "ASExternal"
	case LSAFunctionGroupMembership:
		return "GroupMembership"
	case LSAFunctionNSSAExternal:
		return "NSSAExternal"
	case LSAFunctionLinkLocal:
		return "LinkLocal"
	case LSAFunctionIntraAreaPrefix:
		return "IntraAreaPrefix"
	default:
		return fmt.Sprintf("LSAFunction(%d,scope=%s,unknown=%t)",
			t.FunctionCode(), t.Scope(), t.UnknownBit())
	}
}

// Router LSA flag bits (low nibble of the 16-bit flags word).
const (
	RouterFlagE uint16 = 0x0001
	RouterFlagB uint16 = 0x0002
	RouterFlagX uint16 = 0x0004
	RouterFlagN uint16 = 0x0008
)

// Router link types.
const (
	RouterLinkPointToPoint      uint16 = 1
	RouterLinkTransitNetwork    uint16 = 2
	RouterLinkVirtualLink       uint16 = 3
	RouterLinkPointToMultiPoint uint16 = 4
)

// Database Description flags. Bit positions follow RFC 5340 A.3.3:
// 0 0 0 0 F S O D.
const (
	DDFlagD uint8 = 0x01
	DDFlagO uint8 = 0x02
	DDFlagS uint8 = 0x04
	DDFlagF uint8 = 0x08
)

// AS-External and NSSA-External flag bits. The flags occupy the low
// three bits of the first octet; the metric is 24 bits wide.
const (
	ExternalFlagE uint8 = 0x04
	ExternalFlagF uint8 = 0x02
	ExternalFlagT uint8 = 0x01
)
