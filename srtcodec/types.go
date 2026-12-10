// Package srtcodec provides a panic-free, streaming codec for SRT (Secure
// Reliable Transport) data and control packets as carried on a continuous
// byte stream.
//
// SRT itself is a datagram protocol. When packets are carried over an
// ordered byte transport (the gateway's bypass/side-channel case) every
// SRT packet is framed with a 4-byte big-endian length prefix. The Decoder
// consumes such a stream incrementally, tolerates arbitrary input
// fragmentation, bounds its internal buffer, and reports malformed frames
// via typed errors instead of panicking.
package srtcodec

// Control type values in the second 16-bit word of an SRT control header.
const (
	TypeHandshake = 0x0000 // UDT/SRT handshake (CIF with TLV extensions).
	TypeKeepAlive = 0x0001 // Keep-alive, empty CIF.
	TypeACK       = 0x0002 // Acknowledgement, fixed six-word CIF.
	TypeNAK       = 0x0003 // Lost-sequence list (singles and ranges).
	TypeShutdown  = 0x0005 // Connection shutdown, empty CIF.
)

// Message position flags (PP bits) carried in bits 30-31 of the data
// header's message-number field.
const (
	PositionMiddle = 0 // Continuation packet of a message.
	PositionFirst  = 1 // First packet of a multi-packet message.
	PositionLast   = 2 // Last packet of a multi-packet message.
	PositionSolo   = 3 // Single-packet message.
)

// SRT wire-level sizes.
const (
	HeaderSize          = 16 // Common header size for data and control packets.
	LengthFieldSize     = 4  // Streaming frame length prefix size.
	handshakeBaseCIF    = 48 // Twelve 32-bit words.
	ackCIFSize          = 24 // Six 32-bit words.
	dataExtensionHeader = 4  // Type word plus length word.
)

// DefaultMaxBuffer is the default upper bound on the number of bytes a
// single Decoder retains at any time (pending frame inclusive).
const DefaultMaxBuffer = 4 << 20 // 4 MiB.

// DataExtFEC is the only extension type assigned to SRT data packets
// (packet-level FEC). It mirrors SRT_EXT_FEC in libsrt.
const DataExtFEC uint16 = 1

// PacketType identifies the decoded SRT packet kind.
type PacketType uint8

const (
	PacketData      PacketType = iota // Data packet (possibly with extension).
	PacketHandshake                   // Handshake with optional TLV extensions.
	PacketKeepAlive                   // Keep-alive.
	PacketACK                         // Acknowledgement.
	PacketNAK                         // Lost-sequence list.
	PacketShutdown                    // Shutdown.
)

func (t PacketType) String() string {
	switch t {
	case PacketData:
		return "data"
	case PacketHandshake:
		return "handshake"
	case PacketKeepAlive:
		return "keepalive"
	case PacketACK:
		return "ack"
	case PacketNAK:
		return "nak"
	case PacketShutdown:
		return "shutdown"
	default:
		return "unknown"
	}
}

// DataExtension is the optional extension block of a data packet. Only the
// FIRST and SOLO packets of a message may carry one. Length is expressed in
// 32-bit content words; the on-wire block size is therefore
// 4*(Length+1) bytes (header word plus content words).
type DataExtension struct {
	Type   uint16
	Length uint16 // Content length in 32-bit words (>= 1 on the wire).
	Data   []byte // 4*Length content bytes.
}

// HandshakeTLV is one handshake extension encoded as Type-Length-Value.
// Length is counted in bytes and every on-wire TLV is 4-byte aligned.
type HandshakeTLV struct {
	Type   uint16
	Length uint16
	Value  []byte
}

// Handshake is the fixed twelve-word handshake control information field
// plus its TLV extensions.
type Handshake struct {
	Version       uint32
	ISN           uint32
	MTU           uint32
	FlowWindow    uint32
	HandshakeType uint32
	SocketID      uint32
	SynCookie     uint32
	PeerIP        uint32
	PeerPort      uint16
	Reserved      uint16
	Extensions    []HandshakeTLV
}

// ACKInfo is the fixed six-word CIF of an ACK packet.
type ACKInfo struct {
	LastACKedSeq uint32
	RTT          uint32
	RTTVariance  uint32
	BufAvail     uint32
	RecvRate     uint32
	EstLinkCap   uint32
}

// NAKRange is one entry of a NAK loss list. First == Last denotes a single
// lost sequence number; otherwise it denotes the inclusive interval
// [First, Last].
type NAKRange struct {
	First uint32
	Last  uint32
}

// Packet is a decoded SRT packet.
//
// The type discriminator is Type; only the fields relevant to that type are
// populated:
//
//   - PacketData: SeqNo, Position, Order, DataExt, Payload.
//   - PacketHandshake: SeqNo (ACK indicator), Handshake.
//   - PacketACK: SeqNo (ACK number), ACK.
//   - PacketNAK: SeqNo, NAK.
//   - PacketKeepAlive / PacketShutdown: SeqNo, Socket.
//
// Slices returned by the decoding entry points alias the input buffer and
// stay valid only until the next Decoder method call or input reuse.
type Packet struct {
	Type          PacketType
	SeqNo         uint32 // Sequence number (data) or control info field 1.
	Socket        uint32 // Destination socket ID.
	Position      uint8  // Data packet position flag (0..3).
	Order         bool   // Data packet order flag.
	MessageNumber uint32 // Data packet message number (29 bits).
	DataExt       *DataExtension
	Payload       []byte

	Handshake *Handshake
	ACK       *ACKInfo
	NAK       []NAKRange
}

// IsControl reports whether the packet is a control packet.
func (p *Packet) IsControl() bool { return p.Type != PacketData }
