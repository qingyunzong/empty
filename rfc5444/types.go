package rfc5444

// Packet is a complete RFC 5444 packet.
type Packet struct {
	// Version is the 4-bit packet version. Decoded packets always have 0.
	Version uint8

	HasSequenceNumber bool
	SequenceNumber    uint16

	// HasTLVBlock preserves the phastlv bit when a decoded packet has an
	// empty packet TLV block. TLVs also causes a block to be encoded.
	HasTLVBlock bool
	TLVs        []TLV

	Messages []*Message
}

// Message is one RFC 5444 message inside a Packet.
type Message struct {
	Type          uint8
	AddressLength int

	HasOriginator bool
	Originator    []byte

	HasHopLimit bool
	HopLimit    uint8

	HasHopCount bool
	HopCount    uint8

	HasSequenceNumber bool
	SequenceNumber    uint16

	TLVs []TLV

	AddressBlocks []*AddressBlock

	// Size is the decoded msg-size value. It is recomputed by Encode.
	Size int
}

// AddressObject is one address or address prefix in an AddressBlock.
type AddressObject struct {
	Address []byte

	// PrefixLength is measured in bits. HasPrefixLength is false when the
	// block omitted prefix fields and the object has the full address length.
	PrefixLength    int
	HasPrefixLength bool
}

// AddressBlock is an RFC 5444 address block and its following Address TLV
// block. TLVs belong to the block immediately following the address data.
type AddressBlock struct {
	AddressLength int
	Objects       []AddressObject

	// PrefixEncoding controls encoding of prefix-length fields. The zero
	// value PrefixAuto selects the most compact valid representation.
	PrefixEncoding PrefixEncoding

	// TLVs are encoded in the Address Block TLV Block after this block.
	TLVs []TLV

	// The following fields retain the decoded wire representation. They are
	// informational; Encode recomputes an optimal compression from Objects.
	Flags              uint8
	HasHead            bool
	HeadLength         int
	Head               []byte
	TailMode           TailMode
	TailLength         int
	Tail               []byte
	SinglePrefixLength uint8
	PrefixLengths      []uint8
}

// TLV is one Packet, Message, or Address Block TLV.
type TLV struct {
	Type uint8

	HasTypeExtension bool
	TypeExtension    uint8

	// IndexMode is meaningful for Address TLVs. Packet and Message TLVs must
	// use IndexAll and have no index bytes.
	IndexMode  IndexMode
	IndexStart int
	IndexStop  int

	HasValue bool
	Value    []byte

	// ExtendedLength forces the 16-bit TLV length field. Values longer than
	// 255 octets automatically use the extended length.
	ExtendedLength bool

	// MultiValue divides Value equally across IndexStop-IndexStart+1 addresses.
	MultiValue bool

	// RawFlags retains the decoded tlv-flags octet for inspection.
	RawFlags uint8
}

// TLVBlock is a decoded <tlv-block>.
type TLVBlock struct {
	Length int
	TLVs   []TLV
}
