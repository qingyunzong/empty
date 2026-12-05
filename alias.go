package rfc5444

// This root package is a convenience import path for the RFC 5444 codec.
// The implementation lives in ./rfc5444; all exported names are aliased or
// forwarded here so both import paths are available:
//
//	import "prescreen.local/ps-bab6ad174c"          // package rfc5444
//	import "prescreen.local/ps-bab6ad174c/rfc5444"  // package rfc5444

import (
	"net"

	core "prescreen.local/ps-bab6ad174c/rfc5444"
)

const (
	Version0                     = core.Version0
	PacketFlagSequence           = core.PacketFlagSequence
	PacketFlagTLV                = core.PacketFlagTLV
	MessageFlagOriginator        = core.MessageFlagOriginator
	MessageFlagHopLimit          = core.MessageFlagHopLimit
	MessageFlagHopCount          = core.MessageFlagHopCount
	MessageFlagSequence          = core.MessageFlagSequence
	MessageAddressLengthMask     = core.MessageAddressLengthMask
	AddressFlagHasHead           = core.AddressFlagHasHead
	AddressFlagHasFullTail       = core.AddressFlagHasFullTail
	AddressFlagHasZeroTail       = core.AddressFlagHasZeroTail
	AddressFlagHasSinglePrefix   = core.AddressFlagHasSinglePrefix
	AddressFlagHasMultiplePrefix = core.AddressFlagHasMultiplePrefix
	TLVFlagTypeExtension         = core.TLVFlagTypeExtension
	TLVFlagSingleIndex           = core.TLVFlagSingleIndex
	TLVFlagMultiIndex            = core.TLVFlagMultiIndex
	TLVFlagHasValue              = core.TLVFlagHasValue
	TLVFlagExtendedLength        = core.TLVFlagExtendedLength
	TLVFlagMultiValue            = core.TLVFlagMultiValue
	IPv4AddressLength            = core.IPv4AddressLength
	IPv6AddressLength            = core.IPv6AddressLength
	MaxAddressLength             = core.MaxAddressLength
)

const (
	TLVKindPacket  = core.TLVKindPacket
	TLVKindMessage = core.TLVKindMessage
	TLVKindAddress = core.TLVKindAddress

	IndexAll    = core.IndexAll
	IndexSingle = core.IndexSingle
	IndexRange  = core.IndexRange

	PrefixAuto     = core.PrefixAuto
	PrefixOmit     = core.PrefixOmit
	PrefixSingle   = core.PrefixSingle
	PrefixMultiple = core.PrefixMultiple

	TailNone = core.TailNone
	TailFull = core.TailFull
	TailZero = core.TailZero
)

var (
	ErrInvalidVersion     = core.ErrInvalidVersion
	ErrTruncated          = core.ErrTruncated
	ErrInvalidFlags       = core.ErrInvalidFlags
	ErrInvalidLength      = core.ErrInvalidLength
	ErrInvalidAddress     = core.ErrInvalidAddress
	ErrInvalidPrefix      = core.ErrInvalidPrefix
	ErrInvalidTLV         = core.ErrInvalidTLV
	ErrIndexRange         = core.ErrIndexRange
	ErrOverlappingTLV     = core.ErrOverlappingTLV
	ErrInvalidMessageSize = core.ErrInvalidMessageSize
	ErrTooLarge           = core.ErrTooLarge
)

type (
	TLVKind        = core.TLVKind
	IndexMode      = core.IndexMode
	PrefixEncoding = core.PrefixEncoding
	TailMode       = core.TailMode
	ParseError     = core.ParseError
	Packet         = core.Packet
	Message        = core.Message
	AddressObject  = core.AddressObject
	AddressBlock   = core.AddressBlock
	TLV            = core.TLV
	TLVBlock       = core.TLVBlock
)

func EncodeTLVBlock(tlvs []TLV, kind TLVKind, numAddresses int) ([]byte, error) {
	return core.EncodeTLVBlock(tlvs, kind, numAddresses)
}

func IPv4Bytes(ip net.IP) ([]byte, error) { return core.IPv4Bytes(ip) }

func IPv6Bytes(ip net.IP) ([]byte, error) { return core.IPv6Bytes(ip) }

func TLVInterval(tlv TLV, numAddresses int) (int, int, error) {
	return core.TLVInterval(tlv, numAddresses)
}

func ValidateAddressTLVIntervals(tlvs []TLV, numAddresses int) error {
	return core.ValidateAddressTLVIntervals(tlvs, numAddresses)
}

func NewAddressObject(address []byte, prefixLength int) AddressObject {
	return core.NewAddressObject(address, prefixLength)
}

func NewFullAddressObject(address []byte) AddressObject {
	return core.NewFullAddressObject(address)
}

func NewAddressBlock(addresses [][]byte, prefixLengths []int) (*AddressBlock, error) {
	return core.NewAddressBlock(addresses, prefixLengths)
}

func DecodeAddressBlock(data []byte, addressLength int) (*AddressBlock, int, error) {
	return core.DecodeAddressBlock(data, addressLength)
}

func DecodeAddressBlockWithTLVs(data []byte, addressLength int) (*AddressBlock, int, error) {
	return core.DecodeAddressBlockWithTLVs(data, addressLength)
}

func DecodeMessage(data []byte) (*Message, error) { return core.DecodeMessage(data) }

func ParseMessage(data []byte) (*Message, error) { return core.ParseMessage(data) }

func DecodePacket(data []byte) (*Packet, error) { return core.DecodePacket(data) }

func ParsePacket(data []byte) (*Packet, error) { return core.ParsePacket(data) }
