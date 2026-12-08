package mqtt5

// PacketType is the MQTT 5.0 control packet type (fixed-header high nibble).
type PacketType uint8

const (
	TypeConnect     PacketType = 1
	TypeConnAck     PacketType = 2
	TypePublish     PacketType = 3
	TypePubAck      PacketType = 4
	TypePubRec      PacketType = 5
	TypePubRel      PacketType = 6
	TypePubComp     PacketType = 7
	TypeSubscribe   PacketType = 8
	TypeSubAck      PacketType = 9
	TypeUnsubscribe PacketType = 10
	TypeUnsubAck    PacketType = 11
	TypePingReq     PacketType = 12
	TypePingResp    PacketType = 13
	TypeDisconnect  PacketType = 14
	TypeAuth        PacketType = 15
)

func (t PacketType) String() string {
	switch t {
	case TypeConnect:
		return "CONNECT"
	case TypeConnAck:
		return "CONNACK"
	case TypePublish:
		return "PUBLISH"
	case TypePubAck:
		return "PUBACK"
	case TypePubRec:
		return "PUBREC"
	case TypePubRel:
		return "PUBREL"
	case TypePubComp:
		return "PUBCOMP"
	case TypeSubscribe:
		return "SUBSCRIBE"
	case TypeSubAck:
		return "SUBACK"
	case TypeUnsubscribe:
		return "UNSUBSCRIBE"
	case TypeUnsubAck:
		return "UNSUBACK"
	case TypePingReq:
		return "PINGREQ"
	case TypePingResp:
		return "PINGRESP"
	case TypeDisconnect:
		return "DISCONNECT"
	case TypeAuth:
		return "AUTH"
	default:
		return "PacketType(invalid)"
	}
}

// FixedHeader holds the first byte of a control packet and the remaining
// length decoded from the variable header.
type FixedHeader struct {
	Type            PacketType
	Flags           uint8
	RemainingLength uint32
}

// Dup, QoS and Retain interpret the PUBLISH flag nibble.
func (h FixedHeader) Dup() bool    { return h.Flags&0x08 != 0 }
func (h FixedHeader) QoS() uint8   { return (h.Flags >> 1) & 0x03 }
func (h FixedHeader) Retain() bool { return h.Flags&0x01 != 0 }

// UserProperty is one entry of the repeatable User Property (0x26) pair.
type UserProperty struct {
	Key   string
	Value string
}

// Subscription is one SUBSCRIBE topic filter with its options byte.
type Subscription struct {
	TopicFilter       string
	QoS               uint8
	NoLocal           bool
	RetainAsPublished bool
	RetainHandling    uint8
}

// Properties contains every MQTT 5.0 property. Optional scalars and strings
// are pointers so that "absent", "zero" and (for strings) empty can be told
// apart. Slice fields are nil when the property is absent; a non-nil empty
// slice represents a zero-length binary data property.
type Properties struct {
	PayloadFormatIndicator          *uint8
	MessageExpiryInterval           *uint32
	ContentType                     *string
	ResponseTopic                   *string
	CorrelationData                 []byte
	SubscriptionIdentifier          []uint32
	SessionExpiryInterval           *uint32
	AssignedClientIdentifier        *string
	ServerKeepAlive                 *uint16
	AuthenticationMethod            *string
	AuthenticationData              []byte
	RequestProblemInformation       *uint8
	WillDelayInterval               *uint32
	RequestResponseInformation      *uint8
	ResponseInformation             *string
	ServerReference                 *string
	ReasonString                    *string
	ReceiveMaximum                  *uint16
	TopicAliasMaximum               *uint16
	TopicAlias                      *uint16
	MaximumQoS                      *uint8
	RetainAvailable                 *uint8
	UserProperty                    []UserProperty
	MaximumPacketSize               *uint32
	WildcardSubscriptionAvailable   *uint8
	SubscriptionIdentifierAvailable *uint8
	SharedSubscriptionAvailable     *uint8
}

// Empty reports whether no property is present. An empty (but non-nil)
// correlation/authentication data still counts as present.
func (p *Properties) Empty() bool {
	if p == nil {
		return true
	}
	return p.PayloadFormatIndicator == nil &&
		p.MessageExpiryInterval == nil &&
		p.ContentType == nil &&
		p.ResponseTopic == nil &&
		p.CorrelationData == nil &&
		len(p.SubscriptionIdentifier) == 0 &&
		p.SessionExpiryInterval == nil &&
		p.AssignedClientIdentifier == nil &&
		p.ServerKeepAlive == nil &&
		p.AuthenticationMethod == nil &&
		p.AuthenticationData == nil &&
		p.RequestProblemInformation == nil &&
		p.WillDelayInterval == nil &&
		p.RequestResponseInformation == nil &&
		p.ResponseInformation == nil &&
		p.ServerReference == nil &&
		p.ReasonString == nil &&
		p.ReceiveMaximum == nil &&
		p.TopicAliasMaximum == nil &&
		p.TopicAlias == nil &&
		p.MaximumQoS == nil &&
		p.RetainAvailable == nil &&
		len(p.UserProperty) == 0 &&
		p.MaximumPacketSize == nil &&
		p.WildcardSubscriptionAvailable == nil &&
		p.SubscriptionIdentifierAvailable == nil &&
		p.SharedSubscriptionAvailable == nil
}

// Will is the Will testament carried inside CONNECT.
type Will struct {
	QoS        uint8
	Retain     bool
	Topic      string
	Payload    []byte
	Properties *Properties
}

// Connect is the CONNECT packet (type 1).
type Connect struct {
	CleanStart bool
	KeepAlive  uint16
	ClientID   string
	Username   *string
	Password   []byte
	Will       *Will
	Properties *Properties
}

// ConnAck is the CONNACK packet (type 2).
type ConnAck struct {
	SessionPresent bool
	ReasonCode     ReasonCode
	Properties     *Properties
}

// Publish is the PUBLISH packet (type 3).
type Publish struct {
	Dup        bool
	QoS        uint8
	Retain     bool
	Topic      string
	PacketID   uint16
	Payload    []byte
	Properties *Properties
}

// Ack models PUBACK/PUBREC/PUBREL/PUBCOMP. ShortForm selects the legacy
// two-byte encoding (packet id only); when false the reason code and
// properties are encoded even if they are zero/empty.
type Ack struct {
	PacketID   uint16
	ReasonCode ReasonCode
	Properties *Properties
	ShortForm  bool
}

// Subscribe is the SUBSCRIBE packet (type 8).
type Subscribe struct {
	PacketID      uint16
	Subscriptions []Subscription
	Properties    *Properties
}

// SubAck is the SUBACK packet (type 9).
type SubAck struct {
	PacketID    uint16
	ReasonCodes []ReasonCode
	Properties  *Properties
}

// Unsubscribe is the UNSUBSCRIBE packet (type 10).
type Unsubscribe struct {
	PacketID     uint16
	TopicFilters []string
	Properties   *Properties
}

// UnsubAck is the UNSUBACK packet (type 11).
type UnsubAck struct {
	PacketID    uint16
	ReasonCodes []ReasonCode
	Properties  *Properties
}

// Disconnect is the DISCONNECT packet (type 14). ShortForm selects the
// single-byte encoding.
type Disconnect struct {
	ReasonCode ReasonCode
	Properties *Properties
	ShortForm  bool
}

// Auth is the AUTH packet (type 15). ShortForm selects the single-byte
// encoding (reason code 0x00).
type Auth struct {
	ReasonCode ReasonCode
	Properties *Properties
	ShortForm  bool
}

// Packet is a fully decoded control packet. Exactly one of the typed fields
// is non-nil; PingReq/PingResp use the dedicated empty structs.
type Packet struct {
	Header FixedHeader

	Connect     *Connect
	ConnAck     *ConnAck
	Publish     *Publish
	PubAck      *Ack
	PubRec      *Ack
	PubRel      *Ack
	PubComp     *Ack
	Subscribe   *Subscribe
	SubAck      *SubAck
	Unsubscribe *Unsubscribe
	UnsubAck    *UnsubAck
	PingReq     *struct{}
	PingResp    *struct{}
	Disconnect  *Disconnect
	Auth        *Auth
}

// Type returns the control packet type of a decoded packet.
func (p *Packet) Type() PacketType { return p.Header.Type }
