package rfc5444

// RFC 5444 section 5 wire constants. Flag masks use the bit ordering used
// by the RFC's diagrams: bit 0 is the most significant bit of each field.
const (
	// Version0 is the only packet version defined by RFC 5444.
	Version0 uint8 = 0

	// Packet header flags in the low nibble of the first packet octet.
	PacketFlagSequence uint8 = 0x08 // phaseqnum
	PacketFlagTLV      uint8 = 0x04 // phastlv

	// Message header flags in the high nibble of the second message octet.
	MessageFlagOriginator uint8 = 0x80 // mhasorig
	MessageFlagHopLimit   uint8 = 0x40 // mhashoplimit
	MessageFlagHopCount   uint8 = 0x20 // mhashopcount
	MessageFlagSequence   uint8 = 0x10 // mhasseqnum

	MessageAddressLengthMask uint8 = 0x0f

	// Address block flags.
	AddressFlagHasHead           uint8 = 0x80 // ahashead
	AddressFlagHasFullTail       uint8 = 0x40 // ahasfulltail
	AddressFlagHasZeroTail       uint8 = 0x20 // ahaszerotail
	AddressFlagHasSinglePrefix   uint8 = 0x10 // ahassingleprelen
	AddressFlagHasMultiplePrefix uint8 = 0x08 // ahasmultiprelen

	// TLV flags.
	TLVFlagTypeExtension  uint8 = 0x80 // thastypeext
	TLVFlagSingleIndex    uint8 = 0x40 // thassingleindex
	TLVFlagMultiIndex     uint8 = 0x20 // thasmultiindex
	TLVFlagHasValue       uint8 = 0x10 // thasvalue
	TLVFlagExtendedLength uint8 = 0x08 // thasextlen
	TLVFlagMultiValue     uint8 = 0x04 // tismultivalue

	IPv4AddressLength = 4
	IPv6AddressLength = 16
	MaxAddressLength  = 16
)

// TLVKind identifies the block with which a TLV is associated.
type TLVKind uint8

const (
	TLVKindPacket TLVKind = iota
	TLVKindMessage
	TLVKindAddress
)

// IndexMode describes the RFC 5444 address index mapping of a TLV.
type IndexMode uint8

const (
	IndexAll IndexMode = iota
	IndexSingle
	IndexRange
)

// PrefixEncoding selects how prefix lengths are carried by an AddressBlock.
type PrefixEncoding uint8

const (
	// PrefixAuto chooses the smallest valid prefix encoding.
	PrefixAuto PrefixEncoding = iota
	// PrefixOmit emits no prefix-length fields; every object has the maximum.
	PrefixOmit
	// PrefixSingle emits one prefix length for every address object.
	PrefixSingle
	// PrefixMultiple emits one prefix length per address object.
	PrefixMultiple
)

// TailMode describes the common-tail representation used by an AddressBlock.
type TailMode uint8

const (
	TailNone TailMode = iota
	TailFull
	TailZero
)
