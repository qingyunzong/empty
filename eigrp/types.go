// Package eigrp implements a memory-bounded, panic-safe codec for EIGRP
// packet streams as defined by RFC 7868 ("EIGRP for the Rest of Us").
//
// The package supports one-shot frame decode/encode as well as a streaming
// Decoder that tolerates arbitrary input fragmentation while never
// exceeding a configurable working-memory ceiling. Every bounds check is
// explicit, so malformed, truncated or adversarial input produces errors
// instead of out-of-range slice panics.
package eigrp

import "encoding/binary"

// ProtocolVersion is the only EIGRP header version defined by RFC 7868.
const ProtocolVersion = 2

// HeaderLen is the fixed size of the common EIGRP header in bytes.
const HeaderLen = 20

// DefaultMaxMemory is the default per-decoder working-memory ceiling.
const DefaultMaxMemory = 4 * 1024 * 1024

// Header flag bits (RFC 7868 section 2.3.1).
const (
	FlagInit     = 0x0001
	FlagCondRecv = 0x0002
	FlagRestart  = 0x0004
	FlagRS       = 0x0008
	FlagEOT      = 0x00010
)

// Opcodes assigned in RFC 7868 section 2.3.2. Values 7 and 10 are
// reserved/unassigned and rejected by this package.
const (
	OpcodeUpdate   = 1
	OpcodeRequest  = 2
	OpcodeQuery    = 3
	OpcodeReply    = 4
	OpcodeHello    = 5
	OpcodeIPXSAP   = 6
	OpcodeAck      = 8
	OpcodeSIAQuery = 9
)

// TLV type numbers (RFC 7868 section 2.3.3).
const (
	TLVParameters         = 0x0001
	TLVAuthentication     = 0x0002
	TLVSequence           = 0x0003
	TLVSoftwareVersion    = 0x0004
	TLVNextMulticastSeq   = 0x0005
	TLVIPv4InternalRoutes = 0x0102
	TLVIPv4ExternalRoutes = 0x0103
	TLVIPv6InternalRoutes = 0x0402
	TLVIPv6ExternalRoutes = 0x0403
)

// Address family widths in bits.
const (
	ipv4Bits = 32
	ipv6Bits = 128
)

// Header is the 20-byte common EIGRP header.
type Header struct {
	Version  uint8
	Opcode   uint8
	Checksum uint16
	Flags    uint16
	SeqNum   uint32
	AckNum   uint32
	ASNumber uint32
}

// Packet is one fully validated EIGRP frame. TLV holds owned copies of
// every decoded TLV; packets never reference the decoder's scratch buffer.
type Packet struct {
	Header Header
	TLV    []TLV
}

// TLV is a decoded type-length-value element. All concrete TLV types
// implement this interface; unrecognized elements are returned as *RawTLV.
type TLV interface {
	// Type returns the network-order TLV type number.
	Type() uint16

	// marshalTo appends the full TLV (header included) to dst.
	marshalTo(dst []byte) ([]byte, error)
}

// RawTLV preserves an unrecognized TLV byte-for-byte so that a decode
// followed by an encode remains a true round trip.
type RawTLV struct {
	TLVType uint16
	// Body excludes the four-byte TLV header.
	Body []byte
}

func (t *RawTLV) Type() uint16 { return t.TLVType }

// ParametersTLV is the General Parameters TLV (type 0x0001). It carries
// the neighbor/process state exchanged inside Hello packets.
type ParametersTLV struct {
	IOSMajorVersion        uint8
	IOSMinorVersion        uint8
	EIGRPMajorVersion      uint8
	EIGRPMinorVersion      uint8
	NextMulticastSeq       uint32
	Reserved               uint32
	K1, K2, K3, K4, K5, K6 uint8
	HoldTime               uint16
	HelloInterval          uint16
	// TopologyID is non-nil only when the 26-byte (or longer) RFC 7868
	// layout including the four-byte topology identifier is present.
	TopologyID *uint32
	// Pad retains any vendor extension bytes beyond the defined 22/26
	// byte body layout.
	Pad []byte
}

// SoftwareVersionTLV is the EIGRP Software Version TLV (type 0x0004).
type SoftwareVersionTLV struct {
	IOSMajorVersion   uint8
	IOSMinorVersion   uint8
	EIGRPMajorVersion uint8
	EIGRPMinorVersion uint8
	// Reserved1 is the trailing reserved byte of the five-octet body.
	Reserved1 uint8
	// Pad retains any vendor extension bytes beyond the five defined bytes.
	Pad []byte
}

// NextMulticastSeqTLV is the Next Multicast Sequence TLV (type 0x0005).
type NextMulticastSeqTLV struct {
	NextMulticastSeq uint32
	// Pad retains any vendor extension bytes beyond the four defined bytes.
	Pad []byte
}

// RouteMetrics contains the fields shared by every route TLV.
type RouteMetrics struct {
	NextHop           [16]byte
	OriginatingRouter [4]byte
	ASNumber          uint32
	FeasibleDistance  uint32
	ReportedDistance  uint32
	// DestPrefix is the variable-length destination prefix, packed in
	// network order and containing ceil(PrefixLen/8) bytes.
	DestPrefix []byte
	PrefixLen  uint8
}

// ExternalMetrics is the External Metrics block appended to external
// route TLVs. The legacy 20-byte block omits ExternalAttributeID; the
// 24-byte RFC 7868 block includes it.
type ExternalMetrics struct {
	RouterID         uint32
	ExternalAS       uint32
	ExternalTag      uint32
	ExternalMetric   uint32
	Reserved1        uint8
	Reserved2        uint8
	ExternalProtocol uint8
	Flags            uint8
	// HasAttributeID selects the 24-byte RFC 7868 layout when true and
	// the legacy 20-byte layout when false.
	HasAttributeID      bool
	ExternalAttributeID uint32
}

// IPv4InternalRoute is an IPv4 Internal Routes TLV (type 0x0102).
type IPv4InternalRoute struct {
	RouteMetrics
}

// IPv4ExternalRoute is an IPv4 External Routes TLV (type 0x0103).
type IPv4ExternalRoute struct {
	RouteMetrics
	ExternalMetrics
}

// IPv6InternalRoute is an IPv6 Internal Routes TLV (type 0x0402).
type IPv6InternalRoute struct {
	RouteMetrics
}

// IPv6ExternalRoute is an IPv6 External Routes TLV (type 0x0403).
type IPv6ExternalRoute struct {
	RouteMetrics
	ExternalMetrics
}

func (*ParametersTLV) Type() uint16       { return TLVParameters }
func (*SoftwareVersionTLV) Type() uint16  { return TLVSoftwareVersion }
func (*NextMulticastSeqTLV) Type() uint16 { return TLVNextMulticastSeq }
func (*IPv4InternalRoute) Type() uint16   { return TLVIPv4InternalRoutes }
func (*IPv4ExternalRoute) Type() uint16   { return TLVIPv4ExternalRoutes }
func (*IPv6InternalRoute) Type() uint16   { return TLVIPv6InternalRoutes }
func (*IPv6ExternalRoute) Type() uint16   { return TLVIPv6ExternalRoutes }

// ValidOpcode reports whether opcode is one of the opcodes assigned by
// RFC 7868 (1-6, 8 and 9).
func ValidOpcode(opcode uint8) bool {
	switch opcode {
	case OpcodeUpdate, OpcodeRequest, OpcodeQuery, OpcodeReply,
		OpcodeHello, OpcodeIPXSAP, OpcodeAck, OpcodeSIAQuery:
		return true
	default:
		return false
	}
}

// be16/be32 are thin aliases used for compact, allocation-free encoding.
func be16(b []byte, v uint16) { binary.BigEndian.PutUint16(b, v) }
func be32(b []byte, v uint32) { binary.BigEndian.PutUint32(b, v) }
func u16(b []byte) uint16     { return binary.BigEndian.Uint16(b) }
func u32(b []byte) uint32     { return binary.BigEndian.Uint32(b) }

// clone returns an owned copy of b, or nil for nil input.
func clone(b []byte) []byte {
	if b == nil {
		return nil
	}
	c := make([]byte, len(b))
	copy(c, b)
	return c
}

// ceilBits returns the number of whole bytes required for n bits.
func ceilBits(n uint8) int { return (int(n) + 7) / 8 }
