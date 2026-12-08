package mqtt5

import "fmt"

// MQTT 5.0 property identifiers (spec section 2.2.2.2).
const (
	propPayloadFormatIndicator          = 1
	propMessageExpiryInterval           = 2
	propContentType                     = 3
	propResponseTopic                   = 8
	propCorrelationData                 = 9
	propSubscriptionIdentifier          = 11
	propSessionExpiryInterval           = 17
	propAssignedClientIdentifier        = 18
	propServerKeepAlive                 = 19
	propAuthenticationMethod            = 21
	propAuthenticationData              = 22
	propRequestProblemInformation       = 23
	propWillDelayInterval               = 24
	propRequestResponseInformation      = 25
	propResponseInformation             = 26
	propServerReference                 = 28
	propReasonString                    = 31
	propReceiveMaximum                  = 33
	propTopicAliasMaximum               = 34
	propTopicAlias                      = 35
	propMaximumQoS                      = 36
	propRetainAvailable                 = 37
	propUserProperty                    = 38
	propMaximumPacketSize               = 39
	propWildcardSubscriptionAvailable   = 40
	propSubscriptionIdentifierAvailable = 41
	propSharedSubscriptionAvailable     = 42
)

// propertyContext selects which properties are legal on the enclosing
// packet (or the CONNECT will block).
type propertyContext uint8

const (
	ctxConnect propertyContext = iota
	ctxWill
	ctxConnAck
	ctxPublish
	ctxAck
	ctxSubscribe
	ctxSubAck
	ctxUnsubscribe
	ctxUnsubAck
	ctxDisconnect
	ctxAuth
)

func mask(ids ...uint64) uint64 {
	var m uint64
	for _, id := range ids {
		m |= 1 << id
	}
	return m
}

var allowedByContext = [...]uint64{
	ctxConnect:     mask(17, 21, 22, 23, 25, 33, 34, 38, 39),
	ctxWill:        mask(1, 2, 3, 8, 9, 24, 38),
	ctxConnAck:     mask(17, 18, 19, 21, 22, 26, 28, 31, 33, 34, 36, 37, 38, 39, 40, 41, 42),
	ctxPublish:     mask(1, 2, 3, 8, 9, 11, 35, 38),
	ctxAck:         mask(31, 38),
	ctxSubscribe:   mask(11, 38),
	ctxSubAck:      mask(31, 38),
	ctxUnsubscribe: mask(38),
	ctxUnsubAck:    mask(31, 38),
	ctxDisconnect:  mask(17, 28, 31, 38),
	ctxAuth:        mask(21, 22, 31, 38),
}

// propertyKind describes the on-wire value encoding of a property.
type propertyKind uint8

const (
	kindU8 propertyKind = iota
	kindU16
	kindU32
	kindVBI
	kindString
	kindBinary
	kindStringPair
)

type propertySpec struct {
	id   uint16
	kind propertyKind
}

var propertySpecs = map[uint16]propertySpec{
	1:  {1, kindU8},
	2:  {2, kindU32},
	3:  {3, kindString},
	8:  {8, kindString},
	9:  {9, kindBinary},
	11: {11, kindVBI},
	17: {17, kindU32},
	18: {18, kindString},
	19: {19, kindU16},
	21: {21, kindString},
	22: {22, kindBinary},
	23: {23, kindU8},
	24: {24, kindU32},
	25: {25, kindU8},
	26: {26, kindString},
	28: {28, kindString},
	31: {31, kindString},
	33: {33, kindU16},
	34: {34, kindU16},
	35: {35, kindU16},
	36: {36, kindU8},
	37: {37, kindU8},
	38: {38, kindStringPair},
	39: {39, kindU32},
	40: {40, kindU8},
	41: {41, kindU8},
	42: {42, kindU8},
}

func boolFlagOK(v uint8) bool { return v == 0 || v == 1 }

// decodeProperties parses a complete property block (Property Length VBI
// plus its contents) from c into a freshly allocated Properties struct.
func decodeProperties(c *cursor, ctx propertyContext) (*Properties, error) {
	length, err := c.vbi()
	if err != nil {
		return nil, err
	}
	if uint64(length) > uint64(c.remaining()) {
		return nil, ErrPropertyLength
	}
	body, err := c.subCursor(int(length))
	if err != nil {
		return nil, ErrPropertyLength
	}
	if body.remaining() == 0 {
		return &Properties{}, nil
	}

	p := &Properties{}
	allowed := allowedByContext[ctx]
	var seen uint64
	// Only User Property is universally repeatable; Subscription Identifier
	// is additionally repeatable inside SUBSCRIBE.
	repeatable := uint64(1) << propUserProperty
	if ctx == ctxSubscribe {
		repeatable |= 1 << propSubscriptionIdentifier
	}

	for body.remaining() > 0 {
		id, err := body.u16()
		if err != nil {
			return nil, wrap(err, "property id")
		}
		spec, known := propertySpecs[id]
		if !known {
			return nil, newErrorf(CodeUnknownProperty, "unknown property id %d", id)
		}
		if allowed&(1<<id) == 0 {
			return nil, newErrorf(CodePropertyNotAllowed, "property %d not allowed here", id)
		}
		if seen&(1<<id) != 0 && repeatable&(1<<id) == 0 {
			return nil, newErrorf(CodeDuplicateProperty, "duplicate property id %d", id)
		}
		seen |= 1 << id

		if err := decodeOneProperty(body, p, spec); err != nil {
			return nil, err
		}
	}
	return p, nil
}

func decodeOneProperty(body *cursor, p *Properties, spec propertySpec) error {
	switch spec.id {
	case propPayloadFormatIndicator:
		v, err := body.byte()
		if err != nil {
			return err
		}
		if !boolFlagOK(v) {
			return newErrorf(CodeBadPropertyValue, "payload format indicator must be 0 or 1, got %d", v)
		}
		p.PayloadFormatIndicator = &v
	case propMessageExpiryInterval:
		v, err := body.u32()
		if err != nil {
			return err
		}
		p.MessageExpiryInterval = &v
	case propContentType:
		v, err := body.mqttString()
		if err != nil {
			return err
		}
		p.ContentType = &v
	case propResponseTopic:
		v, err := body.mqttString()
		if err != nil {
			return err
		}
		if v == "" {
			return newError(CodeBadPropertyValue, "response topic must not be empty")
		}
		p.ResponseTopic = &v
	case propCorrelationData:
		v, err := body.binary()
		if err != nil {
			return err
		}
		p.CorrelationData = v
	case propSubscriptionIdentifier:
		v, err := body.vbi()
		if err != nil {
			return err
		}
		if v == 0 {
			return newError(CodeBadPropertyValue, "subscription identifier must be non-zero")
		}
		p.SubscriptionIdentifier = append(p.SubscriptionIdentifier, v)
	case propSessionExpiryInterval:
		v, err := body.u32()
		if err != nil {
			return err
		}
		p.SessionExpiryInterval = &v
	case propAssignedClientIdentifier:
		v, err := body.mqttString()
		if err != nil {
			return err
		}
		p.AssignedClientIdentifier = &v
	case propServerKeepAlive:
		v, err := body.u16()
		if err != nil {
			return err
		}
		p.ServerKeepAlive = &v
	case propAuthenticationMethod:
		v, err := body.mqttString()
		if err != nil {
			return err
		}
		p.AuthenticationMethod = &v
	case propAuthenticationData:
		v, err := body.binary()
		if err != nil {
			return err
		}
		p.AuthenticationData = v
	case propRequestProblemInformation:
		v, err := body.byte()
		if err != nil {
			return err
		}
		if !boolFlagOK(v) {
			return newErrorf(CodeBadPropertyValue, "request problem information must be 0 or 1, got %d", v)
		}
		p.RequestProblemInformation = &v
	case propWillDelayInterval:
		v, err := body.u32()
		if err != nil {
			return err
		}
		p.WillDelayInterval = &v
	case propRequestResponseInformation:
		v, err := body.byte()
		if err != nil {
			return err
		}
		if !boolFlagOK(v) {
			return newErrorf(CodeBadPropertyValue, "request response information must be 0 or 1, got %d", v)
		}
		p.RequestResponseInformation = &v
	case propResponseInformation:
		v, err := body.mqttString()
		if err != nil {
			return err
		}
		p.ResponseInformation = &v
	case propServerReference:
		v, err := body.mqttString()
		if err != nil {
			return err
		}
		p.ServerReference = &v
	case propReasonString:
		v, err := body.mqttString()
		if err != nil {
			return err
		}
		p.ReasonString = &v
	case propReceiveMaximum:
		v, err := body.u16()
		if err != nil {
			return err
		}
		if v == 0 {
			return newError(CodeBadPropertyValue, "receive maximum must be non-zero")
		}
		p.ReceiveMaximum = &v
	case propTopicAliasMaximum:
		v, err := body.u16()
		if err != nil {
			return err
		}
		p.TopicAliasMaximum = &v
	case propTopicAlias:
		v, err := body.u16()
		if err != nil {
			return err
		}
		if v == 0 {
			return newError(CodeBadPropertyValue, "topic alias must be non-zero")
		}
		p.TopicAlias = &v
	case propMaximumQoS:
		v, err := body.byte()
		if err != nil {
			return err
		}
		if v > 1 {
			return newErrorf(CodeBadPropertyValue, "maximum QoS must be 0 or 1, got %d", v)
		}
		p.MaximumQoS = &v
	case propRetainAvailable:
		v, err := body.byte()
		if err != nil {
			return err
		}
		if !boolFlagOK(v) {
			return newErrorf(CodeBadPropertyValue, "retain available must be 0 or 1, got %d", v)
		}
		p.RetainAvailable = &v
	case propUserProperty:
		k, err := body.mqttString()
		if err != nil {
			return err
		}
		v, err := body.mqttString()
		if err != nil {
			return err
		}
		p.UserProperty = append(p.UserProperty, UserProperty{Key: k, Value: v})
	case propMaximumPacketSize:
		v, err := body.u32()
		if err != nil {
			return err
		}
		if v == 0 {
			return newError(CodeBadPropertyValue, "maximum packet size must be non-zero")
		}
		p.MaximumPacketSize = &v
	case propWildcardSubscriptionAvailable:
		v, err := body.byte()
		if err != nil {
			return err
		}
		if !boolFlagOK(v) {
			return newErrorf(CodeBadPropertyValue, "wildcard subscription available must be 0 or 1, got %d", v)
		}
		p.WildcardSubscriptionAvailable = &v
	case propSubscriptionIdentifierAvailable:
		v, err := body.byte()
		if err != nil {
			return err
		}
		if !boolFlagOK(v) {
			return newErrorf(CodeBadPropertyValue, "subscription identifier available must be 0 or 1, got %d", v)
		}
		p.SubscriptionIdentifierAvailable = &v
	case propSharedSubscriptionAvailable:
		v, err := body.byte()
		if err != nil {
			return err
		}
		if !boolFlagOK(v) {
			return newErrorf(CodeBadPropertyValue, "shared subscription available must be 0 or 1, got %d", v)
		}
		p.SharedSubscriptionAvailable = &v
	default:
		return newErrorf(CodeUnknownProperty, "unknown property id %d", spec.id)
	}
	return nil
}

func newErrorf(code Code, format string, args ...interface{}) *Error {
	return &Error{Code: code, Reason: reasonByCode[code], msg: fmt.Sprintf(format, args...)}
}
