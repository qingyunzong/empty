package lisp

import "net"

// MessageType identifies a LISP control message. Values match the high nibble
// of the first header octet in RFC 9301.
type MessageType uint8

const (
	TypeMapRequest          MessageType = 1
	TypeMapReply            MessageType = 2
	TypeMapRegister         MessageType = 3
	TypeMapNotify           MessageType = 4
	TypeEncapsulatedControl MessageType = 8
)

// String returns the canonical name of the message type.
func (t MessageType) String() string {
	switch t {
	case TypeMapRequest:
		return "Map-Request"
	case TypeMapReply:
		return "Map-Reply"
	case TypeMapRegister:
		return "Map-Register"
	case TypeMapNotify:
		return "Map-Notify"
	case TypeEncapsulatedControl:
		return "Encapsulated-Control-Message"
	default:
		return "Unknown"
	}
}

// AFI is an address family identifier as assigned by IANA. Only the families
// that can be parsed without an external length table are accepted.
type AFI uint16

const (
	AFINone AFI = 0
	AFIIPv4 AFI = 1
	AFIIPv6 AFI = 2
)

// addrWidth returns the fixed address width in bytes of the supported AFIs.
func (a AFI) addrWidth() (int, bool) {
	switch a {
	case AFIIPv4:
		return net.IPv4len, true
	case AFIIPv6:
		return net.IPv6len, true
	default:
		return 0, false
	}
}

// Locator is one entry of a mapping record's locator set (RFC 9301 §6.1.4).
type Locator struct {
	Priority        uint8
	Weight          uint8
	MulticastPrio   uint8
	MulticastWeight uint8
	// R is the local-routing bit (1 = reachable).
	R bool
	// Probe is the probe-nonce flag; when set Nonce is valid.
	Probe bool
	Nonce uint32
	AFI   AFI
	Addr  net.IP
}

// MapRecord is a single EID-to-RLOC mapping entry shared by Map-Reply,
// Map-Register and Map-Notify.
type MapRecord struct {
	TTL           uint32
	LocatorCount  uint8
	MaskLen       uint8
	Action        uint8
	Authoritative bool
	// VersionPresent reports whether Map-Version Number is carried.
	VersionPresent bool
	MapVersion     uint16
	EIDAFI         AFI
	EID            net.IP
	Locators       []Locator
}

// MapRequest models an RFC 9301 Map-Request (type 1).
type MapRequest struct {
	// Authoritative (A), Map-Data-Present (M), Probe (P), SMR (S),
	// SMR-Invoked (SMRi), Pitr (p), Referral (R) header flags.
	Authoritative  bool
	MapDataPresent bool
	Probe          bool
	SMR            bool
	SMRInvoked     bool
	Pitr           bool
	Referral       bool

	Nonce uint64

	// SourceEIDAFI / SourceEID encode the Source-EID field; AFINone means the
	// optional Source-EID is absent.
	SourceEIDAFI AFI
	SourceEID    net.IP

	// ITRRLOCs are the ITR-RLOC (AFI, address) pairs. At least one entry is
	// required on the wire.
	ITRRLOCAFI AFI
	ITRRLOCs   []net.IP

	// EIDs are the requested EID entries; each carries an AFI and a full-width
	// address (mask length is implicit: 32 for IPv4, 128 for IPv6).
	EIDAFI AFI
	EIDs   []net.IP

	// MapReply is present only when MapDataPresent is set.
	MapReply *MapReply
}

// MapReply models an RFC 9301 Map-Reply (type 2).
type MapReply struct {
	Probe    bool
	Enra     bool
	Security bool
	Nonce    uint64
	Records  []MapRecord
}

// MapRegister models an RFC 9301 Map-Register (type 3).
type MapRegister struct {
	ProxyMapReply bool
	WantNotify    bool
	Nonce         uint64
	KeyID         uint16
	AuthData      []byte
	XTRID         uint128
	SiteID        uint64
	Records       []MapRecord
}

// MapNotify models an RFC 9301 Map-Notify (type 4).
type MapNotify struct {
	// R (xTR-ID present) selects whether XTRID/SiteID are carried.
	XTRPresent bool
	Nonce      uint64
	KeyID      uint16
	AuthData   []byte
	XTRID      uint128
	SiteID     uint64
	Records    []MapRecord
}

// EncapsulatedControl models a type-8 LISP encapsulation of another control
// message over IPv4/IPv6 and UDP (RFC 9301 §6.1.8).
type EncapsulatedControl struct {
	SrcIP net.IP
	DstIP net.IP
	// SrcPort and DstPort mirror the inner UDP header.
	SrcPort uint16
	DstPort uint16
	// Inner is the decapsulated control message.
	Inner Message
}

// uint128 models the 16-byte xTR-ID without pulling in math/big.
type uint128 struct {
	Hi, Lo uint64
}

// Message is implemented by every concrete control message.
type Message interface {
	messageType() MessageType
}

func (*MapRequest) messageType() MessageType          { return TypeMapRequest }
func (*MapReply) messageType() MessageType            { return TypeMapReply }
func (*MapRegister) messageType() MessageType         { return TypeMapRegister }
func (*MapNotify) messageType() MessageType           { return TypeMapNotify }
func (*EncapsulatedControl) messageType() MessageType { return TypeEncapsulatedControl }

// MessageTypeOf reports the type tag of a decoded message.
func MessageTypeOf(m Message) MessageType { return m.messageType() }

// DefaultMaxFrameBytes is the default per-decoder buffering ceiling (4 MiB).
const DefaultMaxFrameBytes = 4 << 20

// DefaultMaxEncapsulationDepth is the default maximum number of nested
// Encapsulated Control Message headers accepted inside one frame.
const DefaultMaxEncapsulationDepth = 4
