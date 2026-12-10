// Package bmp implements a safe, streaming codec for BGP Monitoring Protocol
// messages defined by RFC 7854 (BMP version 3).
//
// The package is intended to be embedded by a BMP collector. Decoder reads
// one BMP stream from an io.Reader and never indexes attacker-controlled
// lengths without first checking the available bounds.
package bmp

import (
	"encoding/binary"
	"net"
)

const (
	// Version is the only BMP protocol version accepted by this package.
	Version byte = 3

	// CommonHeaderSize is the size of the BMP common header: version,
	// four-byte total length, and message type.
	CommonHeaderSize = 6

	// PeerHeaderSize is the fixed Per-Peer Header size in RFC 7854.
	PeerHeaderSize = 42

	// PeerUpFixedSize is the Local Address, Local Port, and Remote Port
	// portion preceding Peer Up Information TLVs.
	PeerUpFixedSize = 20

	// DefaultMaxBufferBytes is the default per-connection assembly and
	// maximum accepted frame budget: four MiB.
	DefaultMaxBufferBytes = 4 << 20

	// DefaultMaxBufferSize is a naming alias for DefaultMaxBufferBytes.
	DefaultMaxBufferSize = DefaultMaxBufferBytes
)

// MessageType identifies a BMP common-header message type.
type MessageType uint8

const (
	TypeRouteMonitoring  MessageType = 0
	TypeStatisticsReport MessageType = 1
	TypePeerDown         MessageType = 2
	TypePeerUp           MessageType = 3
	TypeInitiation       MessageType = 4
	TypeTermination      MessageType = 5
	TypeRouteMirroring   MessageType = 6
)

// String returns the RFC 7854 name of a known message type.
func (t MessageType) String() string {
	switch t {
	case TypeRouteMonitoring:
		return "Route Monitoring"
	case TypeStatisticsReport:
		return "Statistics Report"
	case TypePeerDown:
		return "Peer Down Notification"
	case TypePeerUp:
		return "Peer Up Notification"
	case TypeInitiation:
		return "Initiation"
	case TypeTermination:
		return "Termination"
	case TypeRouteMirroring:
		return "Route Mirroring"
	default:
		return "Unknown"
	}
}

// Peer type values from RFC 7854 and RFC 9069.
const (
	PeerTypeGlobal     uint8 = 0
	PeerTypeRDInstance uint8 = 1
	PeerTypeLocal      uint8 = 2
	PeerTypeLocRIB     uint8 = 3
)

// Per-Peer Header flag bits. Bits are numbered from the high-order bit.
const (
	PeerFlagIPv6         byte = 0x80 // V: address is IPv6
	PeerFlagPostPolicy   byte = 0x40 // L: post-policy Adj-RIB-In
	PeerFlagLegacyASPath byte = 0x20 // A: legacy two-byte AS_PATH
	PeerFlagAdjRIBOut    byte = 0x10 // O: Adj-RIB-Out (RFC 8671)
)

// Information TLV types used by Initiation messages.
const (
	InitiationTLVString   uint16 = 0
	InitiationTLVSysDescr uint16 = 1
	InitiationTLVSysName  uint16 = 2
)

// Termination Information TLV types.
const (
	TerminationTLVString uint16 = 0
	TerminationTLVReason uint16 = 1
)

// Termination reason codes carried by TerminationTLVReason.
const (
	TerminationReasonAdministrativelyClosed            uint8 = 0
	TerminationReasonUnspecified                       uint8 = 1
	TerminationReasonOutOfResources                    uint8 = 2
	TerminationReasonRedundantConnection               uint8 = 3
	TerminationReasonPermanentlyAdministrativelyClosed uint8 = 4
)

// Peer Down reason codes defined by RFC 7854.
const (
	PeerDownLocalClosedWithNotification  uint8 = 1
	PeerDownLocalClosedNoNotification    uint8 = 2
	PeerDownRemoteClosedWithNotification uint8 = 3
	PeerDownTLVDataFollows               uint8 = 6 // RFC 9069
)

// TLV is a decoded Type-Length-Value item. Value references the owned
// Message.Raw byte slice returned by Decoder or ParseMessage.
type TLV struct {
	Type  uint16
	Value []byte
}

// PeerHeader is the fixed 42-byte Per-Peer Header.
type PeerHeader struct {
	Type                  uint8
	Flags                 uint8
	Distinguisher         [8]byte
	Address               [16]byte
	AS                    uint32
	BGPID                 [4]byte
	TimestampSeconds      uint32
	TimestampMicroseconds uint32
}

// IsIPv6 reports whether the V flag selects the full 16-byte address.
func (p *PeerHeader) IsIPv6() bool {
	return p != nil && p.Flags&PeerFlagIPv6 != 0
}

// IP returns the peer address. IPv4 addresses are stored in the final four
// bytes of the 16-byte field with the leading twelve bytes zero-filled.
func (p *PeerHeader) IP() net.IP {
	if p == nil {
		return nil
	}
	if p.IsIPv6() {
		return append(net.IP(nil), p.Address[:]...)
	}
	return append(net.IP(nil), p.Address[12:16]...)
}

// SetIP encodes ip into the address field and updates the V flag.
// Other peer flags are preserved.
func (p *PeerHeader) SetIP(ip net.IP) error {
	if p == nil {
		return decodeError(ErrNilMessage, 0, 0, "cannot set IP on nil PeerHeader")
	}
	if v4 := ip.To4(); v4 != nil {
		for i := range p.Address {
			p.Address[i] = 0
		}
		copy(p.Address[12:16], v4)
		p.Flags &^= PeerFlagIPv6
		return nil
	}
	if len(ip) == net.IPv6len {
		copy(p.Address[:], ip)
		p.Flags |= PeerFlagIPv6
		return nil
	}
	return decodeError(ErrInvalidEncode, 0, 0, "peer IP must be IPv4 or IPv6")
}

// Timestamp returns the RFC timestamp as seconds plus microseconds.
func (p *PeerHeader) Timestamp() (seconds uint32, microseconds uint32) {
	return p.TimestampSeconds, p.TimestampMicroseconds
}

// Statistic is one Statistics Report TLV.
type Statistic struct {
	Type  uint16
	Value []byte
}

// Uint32 decodes a big-endian 32-bit statistic value when its length is four.
func (s Statistic) Uint32() (uint32, bool) {
	if len(s.Value) != 4 {
		return 0, false
	}
	return binary.BigEndian.Uint32(s.Value), true
}

// Uint64 decodes a big-endian 64-bit statistic value when its length is eight.
func (s Statistic) Uint64() (uint64, bool) {
	if len(s.Value) != 8 {
		return 0, false
	}
	return binary.BigEndian.Uint64(s.Value), true
}

// AFISAFIGauge decodes the RFC 7854 type 9/10 layout: 2-byte AFI,
// 1-byte SAFI, and an 8-byte big-endian gauge.
func (s Statistic) AFISAFIGauge() (afi uint16, safi uint8, gauge uint64, ok bool) {
	if len(s.Value) != 11 {
		return 0, 0, 0, false
	}
	return binary.BigEndian.Uint16(s.Value[0:2]), s.Value[2], binary.BigEndian.Uint64(s.Value[3:11]), true
}

// MessageBody is implemented by every decoded BMP message payload.
type MessageBody interface{ isBMPMessageBody() }

// RouteMonitoring carries the complete encapsulated BGP PDU.
type RouteMonitoring struct {
	BGP []byte
}

func (*RouteMonitoring) isBMPMessageBody() {}

// StatisticsReport carries the declared count and decoded statistic TLVs.
type StatisticsReport struct {
	Count      uint16
	Statistics []Statistic
}

func (*StatisticsReport) isBMPMessageBody() {}

// NewStatisticsReport creates a report with its wire count kept consistent.
func NewStatisticsReport(items ...Statistic) *StatisticsReport {
	return &StatisticsReport{Count: uint16(len(items)), Statistics: items}
}

// PeerDown carries the reason byte and all following opaque data.
// For reasons 1 and 3 Data is a BGP NOTIFICATION PDU; for reason 2 it is the
// two-byte FSM event code. Reason 6 uses TLV data per RFC 9069.
type PeerDown struct {
	Reason uint8
	Data   []byte
}

func (*PeerDown) isBMPMessageBody() {}

// PeerUp carries TCP endpoint fields and Information TLVs.
type PeerUp struct {
	LocalAddress [16]byte
	LocalPort    uint16
	RemotePort   uint16
	Information  []TLV
}

func (*PeerUp) isBMPMessageBody() {}

// LocalIP returns the local TCP address using the peer header V flag.
func (u *PeerUp) LocalIP(peer *PeerHeader) net.IP {
	if u == nil || peer == nil {
		return nil
	}
	if peer.IsIPv6() {
		return append(net.IP(nil), u.LocalAddress[:]...)
	}
	return append(net.IP(nil), u.LocalAddress[12:16]...)
}

// Initiation carries Initiation Information TLVs.
type Initiation struct {
	Information []TLV
}

func (*Initiation) isBMPMessageBody() {}

// Termination carries Termination Information TLVs.
type Termination struct {
	Information []TLV
}

func (*Termination) isBMPMessageBody() {}

// ReasonCode returns the type-1 termination reason when present and valid.
func (t *Termination) ReasonCode() (uint8, bool) {
	if t == nil {
		return 0, false
	}
	for _, item := range t.Information {
		if item.Type == TerminationTLVReason && len(item.Value) == 1 {
			return item.Value[0], true
		}
	}
	return 0, false
}

// RouteMirroring carries the Route Mirroring TLV sequence after PeerHeader.
type RouteMirroring struct {
	TLVs []TLV
}

func (*RouteMirroring) isBMPMessageBody() {}

// Message is one complete BMP frame.
type Message struct {
	// Offset is the absolute stream offset of this frame when produced by
	// Decoder. ParseMessage leaves it zero.
	Offset int64

	Type       MessageType
	PeerHeader *PeerHeader
	Body       MessageBody

	// Raw is the complete accepted frame, including the common header.
	Raw []byte
}
