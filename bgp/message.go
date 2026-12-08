package bgp

import "encoding/binary"

// Wire constants from RFC 4271 and RFC 4760.
const (
	MarkerSize         = 16
	HeaderSize         = 19
	MaxMessageSize     = 4096
	MinOpenLength      = 29
	MinUpdateLength    = 23
	MinNotificationLen = 21
)

// BGP message types.
const (
	TypeOpen         uint8 = 1
	TypeUpdate       uint8 = 2
	TypeNotification uint8 = 3
	TypeKeepalive    uint8 = 4
)

// RFC 4271 NOTIFICATION error codes.
const (
	ErrorCodeHeader    uint8 = 1
	ErrorCodeOpen      uint8 = 2
	ErrorCodeUpdate    uint8 = 3
	ErrorCodeHoldTimer uint8 = 4
	ErrorCodeFSM       uint8 = 5
	ErrorCodeCease     uint8 = 6
)

// Message Header Error subcodes.
const (
	HeaderSubcodeConnectionNotSynchronized uint8 = 1
	HeaderSubcodeBadMessageLength          uint8 = 2
	HeaderSubcodeBadMessageType            uint8 = 3
)

// OPEN Message Error subcodes.
const (
	OpenSubcodeUnspecific                   uint8 = 0
	OpenSubcodeUnsupportedVersion           uint8 = 1
	OpenSubcodeBadPeerAS                    uint8 = 2
	OpenSubcodeBadBGPIdentifier             uint8 = 3
	OpenSubcodeUnsupportedOptionalParameter uint8 = 4
	OpenSubcodeAuthenticationFailure        uint8 = 5
	OpenSubcodeUnacceptableHoldTime         uint8 = 6
	OpenSubcodeUnsupportedCapability        uint8 = 7
)

// UPDATE Message Error subcodes.
const (
	UpdateSubcodeMalformedAttributeList uint8 = 1
	UpdateSubcodeUnrecognizedWellKnown  uint8 = 2
	UpdateSubcodeMissingWellKnown       uint8 = 3
	UpdateSubcodeAttributeFlagsError    uint8 = 4
	UpdateSubcodeAttributeLengthError   uint8 = 5
	UpdateSubcodeInvalidOrigin          uint8 = 6
	UpdateSubcodeInvalidNextHop         uint8 = 8
	UpdateSubcodeOptionalAttributeError uint8 = 9
	UpdateSubcodeInvalidNetworkField    uint8 = 10
	UpdateSubcodeMalformedASPath        uint8 = 11
)

// Path attribute type codes.
const (
	AttrOrigin              uint8 = 1
	AttrASPath              uint8 = 2
	AttrNextHop             uint8 = 3
	AttrMED                 uint8 = 4
	AttrLocalPref           uint8 = 5
	AttrAtomicAggregate     uint8 = 6
	AttrAggregator          uint8 = 7
	AttrCommunities         uint8 = 8
	AttrOriginatorID        uint8 = 9
	AttrClusterList         uint8 = 10
	AttrExtendedCommunities uint8 = 16
	AttrMPReachNLRI         uint8 = 14
	AttrMPUnreachNLRI       uint8 = 15
	AttrAS4Path             uint8 = 17
	AttrAS4Aggregator       uint8 = 18
	AttrLargeCommunities    uint8 = 32
)

// Path attribute flag bits in the first TLV octet.
const (
	AttrFlagOptional       uint8 = 0x80
	AttrFlagTransitive     uint8 = 0x40
	AttrFlagPartial        uint8 = 0x20
	AttrFlagExtendedLength uint8 = 0x10
	AttrFlagReservedMask   uint8 = 0x0f
)

// Capability codes.
const (
	CapMultiprotocol        uint8 = 1
	CapRouteRefresh         uint8 = 2
	CapFourOctetASN         uint8 = 65
	CapEnhancedRouteRefresh uint8 = 128
)

// Address family identifiers and SAFI values used by this package.
const (
	AFIIPv4       uint16 = 1
	AFIIPv6       uint16 = 2
	SAFIUnicast   uint8  = 1
	SAFIMulticast uint8  = 2
)

// ASTrans is the 2-octet placeholder used when a 4-octet ASN is negotiated.
const ASTrans uint16 = 23456

var bgpMarker = [MarkerSize]byte{
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
}

// DecodeOptions controls wire interpretation.
type DecodeOptions struct {
	// ASNWidth is the AS number width used inside AS_PATH and AS4_PATH.
	// Zero enables strict auto-detection; 2 or 4 forces the encoding.
	ASNWidth int
}

// Option configures DecodeMessage and StreamDecoder.
type Option func(*DecodeOptions)

// WithASNWidth forces AS_PATH segment ASNs to use 2 or 4 octets.
func WithASNWidth(width int) Option {
	return func(o *DecodeOptions) {
		if width == 2 || width == 4 {
			o.ASNWidth = width
		}
	}
}

func defaultDecodeOptions() DecodeOptions { return DecodeOptions{} }

func applyOptions(opts []Option) DecodeOptions {
	o := defaultDecodeOptions()
	for _, opt := range opts {
		if opt != nil {
			opt(&o)
		}
	}
	return o
}

// Message is a decoded BGP PDU. Exactly one of Open, Update, Notification
// is populated for the corresponding type; Keepalive has only header fields.
type Message struct {
	Type         uint8
	Length       uint16
	Raw          []byte
	Open         *OpenMessage
	Update       *UpdateMessage
	Notification *NotificationMessage

	pool *BufferPool
}

// Release returns a pooled frame buffer owned by the message.  It is a
// no-op for messages decoded directly from caller-owned byte slices.  The
// message and all zero-copy slices must not be used after Release.
func (m *Message) Release() {
	if m == nil || m.pool == nil || m.Raw == nil {
		return
	}
	pool := m.pool
	raw := m.Raw
	m.Raw = nil
	m.pool = nil
	pool.Put(raw)
}

func appendHeader(dst []byte, messageType uint8, length int) []byte {
	dst = append(dst, bgpMarker[:]...)
	dst = binary.BigEndian.AppendUint16(dst, uint16(length))
	dst = append(dst, messageType)
	return dst
}
