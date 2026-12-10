package rtr

import (
	"encoding/binary"
	"unicode/utf8"
)

// Version is the single RPKI-RTR protocol version supported (RFC 8210).
const Version uint8 = 0

// DefaultMaxPDU is the default upper bound on a single PDU size and on the
// retained working memory of a Decoder (4 MiB).
const DefaultMaxPDU = 4 << 20

// PDU type numbers assigned by RFC 8210 section 5.
const (
	TypeSerialQuery   uint8 = 1
	TypeResetQuery    uint8 = 2
	TypeCacheResponse uint8 = 3
	TypeIPv4Prefix    uint8 = 4
	TypeIPv6Prefix    uint8 = 6
	TypeEndOfData     uint8 = 7
	TypeCacheReset    uint8 = 8
	TypeRouterKey     uint8 = 9
	TypeErrorReport   uint8 = 10
)

// Fixed on-the-wire sizes of the non-variable PDUs in octets.
const (
	lenSerialQuery    = 12
	lenResetQuery     = 8
	lenCacheResponse  = 8
	lenIPv4Prefix     = 20
	lenIPv6Prefix     = 32
	lenEndOfData      = 24
	lenCacheReset     = 8
	lenErrorReportMin = 20
)

// Prefix announcement / withdrawal flags (RFC 8210 sections 5.6 and 5.7).
const (
	FlagAnnounce uint8 = 1
	FlagWithdraw uint8 = 0
)

// Error Report codes assigned by RFC 8210 section 5.10.
const (
	ErrCodeCorruptData       uint32 = 0
	ErrCodeInternalError     uint32 = 1
	ErrCodeNoDataAvailable   uint32 = 2
	ErrCodeInvalidRequest    uint32 = 3
	ErrCodeUnsupportedProto  uint32 = 4
	ErrCodeUnsupportedPDU    uint32 = 5
	ErrCodeWithdrawalUnknown uint32 = 6
	ErrCodeDuplicateAnnounce uint32 = 7
)

// PDU is implemented by every supported RPKI-RTR PDU. The interface is
// closed: only the concrete types declared in this package satisfy it.
type PDU interface {
	// PDUType returns the RFC 8210 type number.
	PDUType() uint8

	// appendBinary appends the wire encoding of the PDU to dst.
	appendBinary(dst []byte) ([]byte, error)
}

// SerialQuery is a type 1 Serial Query PDU.
type SerialQuery struct {
	Serial uint32
}

func (p *SerialQuery) PDUType() uint8 { return TypeSerialQuery }

func (p *SerialQuery) appendBinary(dst []byte) ([]byte, error) {
	dst = appendHeader(dst, TypeSerialQuery, lenSerialQuery)
	dst = binary.BigEndian.AppendUint32(dst, p.Serial)
	return dst, nil
}

// ResetQuery is a type 2 Reset Query PDU.
type ResetQuery struct{}

func (p *ResetQuery) PDUType() uint8 { return TypeResetQuery }

func (p *ResetQuery) appendBinary(dst []byte) ([]byte, error) {
	dst = appendHeader(dst, TypeResetQuery, lenResetQuery)
	return dst, nil
}

// CacheResponse is a type 3 Cache Response PDU.
type CacheResponse struct {
	SessionID uint16
}

func (p *CacheResponse) PDUType() uint8 { return TypeCacheResponse }

func (p *CacheResponse) appendBinary(dst []byte) ([]byte, error) {
	return appendSessionHeader(dst, TypeCacheResponse, p.SessionID, lenCacheResponse), nil
}

// IPv4Prefix is a type 4 IPv4 Prefix PDU. Use the Flag* constants for
// Flags.
type IPv4Prefix struct {
	Flags            uint8
	PrefixLen        uint8
	MaxLen           uint8
	AutonomousSystem uint32
	Prefix           [4]byte
}

func (p *IPv4Prefix) PDUType() uint8 { return TypeIPv4Prefix }

func (p *IPv4Prefix) appendBinary(dst []byte) ([]byte, error) {
	if p.Flags&^FlagAnnounce != 0 {
		return nil, proto(ErrBadFlags, "IPv4 prefix")
	}
	if p.PrefixLen > 32 || p.MaxLen > 32 || p.MaxLen < p.PrefixLen {
		return nil, proto(ErrBadPrefix, "IPv4 prefix")
	}
	dst = appendHeader(dst, TypeIPv4Prefix, lenIPv4Prefix)
	dst = append(dst, p.Flags, p.PrefixLen, p.MaxLen, 0)
	dst = append(dst, p.Prefix[:]...)
	dst = binary.BigEndian.AppendUint32(dst, p.AutonomousSystem)
	return dst, nil
}

// IPv6Prefix is a type 6 IPv6 Prefix PDU. Use the Flag* constants for
// Flags.
type IPv6Prefix struct {
	Flags            uint8
	PrefixLen        uint8
	MaxLen           uint8
	AutonomousSystem uint32
	Prefix           [16]byte
}

func (p *IPv6Prefix) PDUType() uint8 { return TypeIPv6Prefix }

func (p *IPv6Prefix) appendBinary(dst []byte) ([]byte, error) {
	if p.Flags&^FlagAnnounce != 0 {
		return nil, proto(ErrBadFlags, "IPv6 prefix")
	}
	if p.PrefixLen > 128 || p.MaxLen > 128 || p.MaxLen < p.PrefixLen {
		return nil, proto(ErrBadPrefix, "IPv6 prefix")
	}
	dst = appendHeader(dst, TypeIPv6Prefix, lenIPv6Prefix)
	dst = append(dst, p.Flags, p.PrefixLen, p.MaxLen, 0)
	dst = append(dst, p.Prefix[:]...)
	dst = binary.BigEndian.AppendUint32(dst, p.AutonomousSystem)
	return dst, nil
}

// EndOfData is a type 7 End of Data PDU.
type EndOfData struct {
	SessionID uint16
	Serial    uint32
	Interval  uint32
	Retry     uint32
	Expire    uint32
}

func (p *EndOfData) PDUType() uint8 { return TypeEndOfData }

func (p *EndOfData) appendBinary(dst []byte) ([]byte, error) {
	dst = appendSessionHeader(dst, TypeEndOfData, p.SessionID, lenEndOfData)
	dst = binary.BigEndian.AppendUint32(dst, p.Serial)
	dst = binary.BigEndian.AppendUint32(dst, p.Interval)
	dst = binary.BigEndian.AppendUint32(dst, p.Retry)
	dst = binary.BigEndian.AppendUint32(dst, p.Expire)
	return dst, nil
}

// CacheReset is a type 8 Cache Reset PDU.
type CacheReset struct{}

func (p *CacheReset) PDUType() uint8 { return TypeCacheReset }

func (p *CacheReset) appendBinary(dst []byte) ([]byte, error) {
	dst = appendHeader(dst, TypeCacheReset, lenCacheReset)
	return dst, nil
}

// ErrorReport is a type 10 Error Report PDU.
//
// ErroneousPDU keeps the raw, unparsed bytes of the offending PDU (as
// embedded by the cache), which prevents hostile nesting from expanding
// into parsed objects. ErrorText is required to be valid UTF-8.
type ErrorReport struct {
	ErrorCode    uint32
	ErroneousPDU []byte
	ErrorText    []byte
}

func (p *ErrorReport) PDUType() uint8 { return TypeErrorReport }

func (p *ErrorReport) appendBinary(dst []byte) ([]byte, error) {
	badLen := len(p.ErroneousPDU)
	textLen := len(p.ErrorText)
	if badLen > 0xffffffff || textLen > 0xffffffff {
		return nil, proto(ErrEncode, "error report payload too large")
	}
	// 8 header + 4 error code + 4 nested length + nested + 4 text length + text.
	total := 16 + badLen + 4 + textLen
	if total > 0xffffffff {
		return nil, proto(ErrEncode, "error report too large")
	}
	if !utf8.Valid(p.ErrorText) {
		return nil, proto(ErrBadText, "encode")
	}
	dst = appendHeader(dst, TypeErrorReport, total)
	dst = binary.BigEndian.AppendUint32(dst, p.ErrorCode)
	dst = binary.BigEndian.AppendUint32(dst, uint32(badLen))
	dst = append(dst, p.ErroneousPDU...)
	dst = binary.BigEndian.AppendUint32(dst, uint32(textLen))
	dst = append(dst, p.ErrorText...)
	return dst, nil
}

// appendHeader emits the common 8-octet RPKI-RTR header: Protocol Version,
// PDU Type, two reserved zero octets, and the 32-bit total length.
func appendHeader(dst []byte, pduType uint8, length int) []byte {
	return appendSessionHeader(dst, pduType, 0, length)
}

// appendSessionHeader emits a header whose two reserved octets carry a
// Session ID, as used by Cache Response and End of Data.
func appendSessionHeader(dst []byte, pduType uint8, sessionID uint16, length int) []byte {
	dst = append(dst, Version, pduType)
	dst = binary.BigEndian.AppendUint16(dst, sessionID)
	return binary.BigEndian.AppendUint32(dst, uint32(length))
}

// Encode returns the wire encoding of a single PDU. It is the inverse of
// DecodeFrame: for every supported PDU, DecodeFrame(Encode(p)) round-trips
// to an equal value.
func Encode(p PDU) ([]byte, error) {
	return p.appendBinary(make([]byte, 0, 64))
}
