package sflow

import "net"

// sFlow protocol constants from the sFlow v5 specification.
const (
	Version5 = 5

	// Top-level sample format discriminators.
	SampleFlow          = 1
	SampleCounter       = 2
	SampleExpandedFlow  = 3
	SampleExpandedCount = 4

	// Agent address family discriminators.
	AddressTypeIPv4 = 1
	AddressTypeIPv6 = 2

	// Enterprise 0 flow record formats.
	FlowRawPacketHeader    = 1
	FlowExtendedSwitch     = 1001
	FlowExtendedRouter     = 1002
	FlowExtendedGateway    = 1003
	FlowExtendedUser       = 1004
	FlowExtendedURL        = 1005
	FlowExtendedMLabel     = 1006
	FlowExtendedNAT        = 1007
	FlowExtendedMPLS       = 1008
	FlowExtendedTunnel     = 1009
	FlowExtendedMPLSTunnel = 1010
	FlowExtendedMPLSStack  = 1011
	FlowExtendedVC         = 1012
	FlowExtendedFT         = 1013

	// Enterprise 0 counter record formats.
	CounterGenericInterface = 1
	CounterEthernet         = 2
	CounterTokenRing        = 3
	CounterVLAN             = 4
	CounterIEEE80211        = 5
	CounterVSwitch          = 2000

	// Header protocols carried inside a Raw Packet Header record.
	HeaderProtoEthernet   = 1
	HeaderProtoISO88024   = 2
	HeaderProtoISO88025   = 3
	HeaderProtoFDDI       = 4
	HeaderProtoFrameRelay = 5
	HeaderProtoX25        = 6
	HeaderProtoPPP        = 7
)

const (
	enterpriseBits = 20
	formatBits     = 12
	formatMask     = (1 << formatBits) - 1
	enterpriseMax  = (1 << enterpriseBits) - 1
	formatMax      = formatMask
)

// PackEnterpriseFormat packs a 20-bit enterprise number and a 12-bit
// format number into a single 32-bit XDR word (enterprise in the high
// 20 bits, format in the low 12 bits).
func PackEnterpriseFormat(enterprise, format uint32) uint32 {
	return (enterprise << formatBits) | (format & formatMask)
}

// UnpackEnterpriseFormat splits a packed 32-bit word into its 20-bit
// enterprise and 12-bit format components.
func UnpackEnterpriseFormat(word uint32) (enterprise, format uint32) {
	return word >> formatBits, word & formatMask
}

// DataSource identifies the sFlow data source. On the wire the 32-bit
// source_id splits into an 8-bit type (top byte) and a 24-bit index
// (low three bytes). Both standard and expanded samples normalize to
// this representation.
type DataSource struct {
	Type  uint32
	Index uint32
}

// Encode renders the data source as a packed source_id word.
func (d DataSource) Encode() uint32 {
	return ((d.Type & 0xff) << 24) | (d.Index & 0x00ffffff)
}

// DecodeDataSource parses a packed source_id word.
func DecodeDataSource(sourceID uint32) DataSource {
	return DataSource{Type: sourceID >> 24, Index: sourceID & 0x00ffffff}
}

// FlowRecord is one record inside a flow sample.
type FlowRecord interface {
	FlowEnterprise() uint32
	FlowFormat() uint32
	flowRecord()
}

// CounterRecord is one record inside a counter sample.
type CounterRecord interface {
	CounterEnterprise() uint32
	CounterFormat() uint32
	counterRecord()
}

// RawRecord preserves an unknown enterprise-specific record body. The
// parser stores it instead of failing so remaining records in the
// datagram stay reachable.
type RawRecord struct {
	Enterprise uint32
	Format     uint32
	Data       []byte
}

func (r *RawRecord) FlowEnterprise() uint32    { return r.Enterprise }
func (r *RawRecord) FlowFormat() uint32        { return r.Format }
func (r *RawRecord) flowRecord()               {}
func (r *RawRecord) CounterEnterprise() uint32 { return r.Enterprise }
func (r *RawRecord) CounterFormat() uint32     { return r.Format }
func (r *RawRecord) counterRecord()            {}

// RawPacketHeader (enterprise 0, format 1) carries a truncated
// link-layer frame. HeaderBytes is the unaligned original header; the
// codec applies XDR padding on the wire.
type RawPacketHeader struct {
	HeaderProtocol uint32
	FrameLength    uint32 // full original frame length on the wire
	Stripped       uint32 // bytes removed before sampling
	HeaderLength   uint32 // bytes of header captured (len(HeaderBytes))
	HeaderBytes    []byte
}

func (*RawPacketHeader) FlowEnterprise() uint32 { return 0 }
func (*RawPacketHeader) FlowFormat() uint32     { return FlowRawPacketHeader }
func (*RawPacketHeader) flowRecord()            {}

// ExtendedSwitchData (enterprise 0, format 1001) reports ingress /
// egress VLAN and 802.1p priority.
type ExtendedSwitchData struct {
	SrcVLAN     uint32
	SrcPriority uint32
	DstVLAN     uint32
	DstPriority uint32
}

func (*ExtendedSwitchData) FlowEnterprise() uint32 { return 0 }
func (*ExtendedSwitchData) FlowFormat() uint32     { return FlowExtendedSwitch }
func (*ExtendedSwitchData) flowRecord()            {}

// ExtendedRouterData (enterprise 0, format 1002) reports the route
// next hop and prefix lengths. NextHop is nil when the agent encodes
// the "next hop unknown" variant.
type ExtendedRouterData struct {
	NextHop      net.IP
	SrcPrefixLen uint32
	DstPrefixLen uint32
}

func (*ExtendedRouterData) FlowEnterprise() uint32 { return 0 }
func (*ExtendedRouterData) FlowFormat() uint32     { return FlowExtendedRouter }
func (*ExtendedRouterData) flowRecord()            {}

// GenericInterfaceCounters (enterprise 0, counter format 1).
type GenericInterfaceCounters struct {
	IfIndex            uint32
	IfType             uint32
	IfSpeed            uint64
	IfDirection        uint32
	IfStatus           uint32
	IfInOctets         uint64
	IfInUcastPkts      uint32
	IfInMulticastPkts  uint32
	IfInBroadcastPkts  uint32
	IfInDiscards       uint32
	IfInErrors         uint32
	IfInUnknownProtos  uint32
	IfOutOctets        uint64
	IfOutUcastPkts     uint32
	IfOutMulticastPkts uint32
	IfOutBroadcastPkts uint32
	IfOutDiscards      uint32
	IfOutErrors        uint32
	IfPromiscuousMode  uint32
}

func (*GenericInterfaceCounters) CounterEnterprise() uint32 { return 0 }
func (*GenericInterfaceCounters) CounterFormat() uint32     { return CounterGenericInterface }
func (*GenericInterfaceCounters) counterRecord()            {}

// EthernetCounters (enterprise 0, counter format 2).
type EthernetCounters struct {
	Dot3StatsAlignmentErrors           uint32
	Dot3StatsFCSErrors                 uint32
	Dot3StatsSingleCollisionFrames     uint32
	Dot3StatsMultipleCollisionFrames   uint32
	Dot3StatsSQETestErrors             uint32
	Dot3StatsDeferredTransmissions     uint32
	Dot3StatsLateCollisions            uint32
	Dot3StatsExcessiveCollisions       uint32
	Dot3StatsInternalMacTransmitErrors uint32
	Dot3StatsCarrierSenseErrors        uint32
	Dot3StatsFrameTooLongs             uint32
	Dot3StatsInternalMacReceiveErrors  uint32
	Dot3HCStatsSymbolErrors            uint32
}

func (*EthernetCounters) CounterEnterprise() uint32 { return 0 }
func (*EthernetCounters) CounterFormat() uint32     { return CounterEthernet }
func (*EthernetCounters) counterRecord()            {}

// Sample is a single sample block inside a datagram.
type Sample interface {
	SampleFormat() uint32
	Sequence() uint32
	Source() DataSource
	sample()
}

// FlowSample is the standard flow sample (format 1).
type FlowSample struct {
	SequenceNum  uint32
	SourceID     DataSource
	SamplingRate uint32 // N: 1-in-N sampling probability
	SamplePool   uint32
	Drops        uint32
	InputIf      uint32
	OutputIf     uint32
	Records      []FlowRecord
}

func (*FlowSample) SampleFormat() uint32 { return SampleFlow }
func (s *FlowSample) Sequence() uint32   { return s.SequenceNum }
func (s *FlowSample) Source() DataSource { return s.SourceID }
func (*FlowSample) sample()              {}

// ExpandedFlowSample is the expanded flow sample (format 3). The
// fields carry the same semantics as FlowSample but the source,
// interfaces and record headers are encoded in expanded form.
type ExpandedFlowSample struct {
	SequenceNum  uint32
	SourceID     DataSource
	SamplingRate uint32
	SamplePool   uint32
	Drops        uint32
	InputIf      uint32
	OutputIf     uint32
	Records      []FlowRecord
}

func (*ExpandedFlowSample) SampleFormat() uint32 { return SampleExpandedFlow }
func (s *ExpandedFlowSample) Sequence() uint32   { return s.SequenceNum }
func (s *ExpandedFlowSample) Source() DataSource { return s.SourceID }
func (*ExpandedFlowSample) sample()              {}

// CounterSample is the standard counter sample (format 2).
type CounterSample struct {
	SequenceNum uint32
	SourceID    DataSource
	Records     []CounterRecord
}

func (*CounterSample) SampleFormat() uint32 { return SampleCounter }
func (s *CounterSample) Sequence() uint32   { return s.SequenceNum }
func (s *CounterSample) Source() DataSource { return s.SourceID }
func (*CounterSample) sample()              {}

// ExpandedCounterSample is the expanded counter sample (format 4).
type ExpandedCounterSample struct {
	SequenceNum uint32
	SourceID    DataSource
	Records     []CounterRecord
}

func (*ExpandedCounterSample) SampleFormat() uint32 { return SampleExpandedCount }
func (s *ExpandedCounterSample) Sequence() uint32   { return s.SequenceNum }
func (s *ExpandedCounterSample) Source() DataSource { return s.SourceID }
func (*ExpandedCounterSample) sample()              {}

// RawSample preserves an unknown top-level sample block so parsing of
// subsequent samples continues.
type RawSample struct {
	Format uint32
	Data   []byte
}

func (*RawSample) SampleFormat() uint32 { return 0 }
func (s *RawSample) Sequence() uint32   { return 0 }
func (s *RawSample) Source() DataSource { return DataSource{} }
func (*RawSample) sample()              {}

// Datagram is a decoded sFlow v5 UDP payload.
type Datagram struct {
	Version      uint32
	AgentAddress net.IP
	SubAgentID   uint32
	SequenceNum  uint32
	UptimeMS     uint32
	Samples      []Sample
}
