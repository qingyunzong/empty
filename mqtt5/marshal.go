package mqtt5

// Encode serializes the packet to wire bytes, appending them to dst. A nil
// dst allocates a new buffer. All protocol validation performed by Decode
// is applied here as well, so malformed in-memory packets cannot be
// emitted.
func (p *Packet) Encode(dst []byte) ([]byte, error) {
	if p == nil {
		return nil, newError(CodeInvalidPacket, "nil packet")
	}
	body, flags, err := p.buildBody()
	if err != nil {
		return nil, err
	}
	if len(body) > MaxVBI {
		return nil, ErrPacketTooLarge
	}
	dst = append(dst, byte(p.Header.Type)<<4|flags)
	dst, err = appendVBI(dst, uint32(len(body)))
	if err != nil {
		return nil, err
	}
	p.Header.RemainingLength = uint32(len(body))
	return append(dst, body...), nil
}

// MarshalBinary implements encoding.BinaryMarshaler.
func (p *Packet) MarshalBinary() ([]byte, error) {
	return p.Encode(nil)
}

func (p *Packet) buildBody() ([]byte, uint8, error) {
	switch p.Header.Type {
	case TypeConnect:
		return p.buildConnect()
	case TypeConnAck:
		return p.buildConnAck()
	case TypePublish:
		return p.buildPublish()
	case TypePubAck, TypePubRec, TypePubRel, TypePubComp:
		return p.buildAck()
	case TypeSubscribe:
		return p.buildSubscribe()
	case TypeSubAck:
		return p.buildSubAck()
	case TypeUnsubscribe:
		return p.buildUnsubscribe()
	case TypeUnsubAck:
		return p.buildUnsubAck()
	case TypePingReq, TypePingResp:
		return nil, 0, nil
	case TypeDisconnect:
		return p.buildDisconnect()
	case TypeAuth:
		return p.buildAuth()
	default:
		return nil, 0, ErrBadPacketType
	}
}

func (p *Packet) buildConnect() ([]byte, uint8, error) {
	c := p.Connect
	if c == nil {
		return nil, 0, newError(CodeInvalidPacket, "CONNECT payload missing")
	}
	var body []byte
	var err error
	if body, err = appendString(body, "MQTT"); err != nil {
		return nil, 0, err
	}
	body = append(body, 5)

	var flags byte
	if c.CleanStart {
		flags |= 0x02
	}
	if c.Will != nil {
		if c.Will.QoS > 2 {
			return nil, 0, newError(CodeBadQoS, "will QoS must be 0..2")
		}
		flags |= 0x04
		flags |= c.Will.QoS << 3
		if c.Will.Retain {
			flags |= 0x20
		}
	}
	if c.Password != nil {
		flags |= 0x40
	}
	if c.Username != nil {
		flags |= 0x80
	}
	body = append(body, flags)
	body = appendU16(body, c.KeepAlive)

	if body, err = encodeProperties(body, c.Properties, ctxConnect); err != nil {
		return nil, 0, wrap(err, "connect properties")
	}
	if body, err = appendString(body, c.ClientID); err != nil {
		return nil, 0, wrap(err, "client id")
	}
	if c.Will != nil {
		if body, err = encodeProperties(body, c.Will.Properties, ctxWill); err != nil {
			return nil, 0, wrap(err, "will properties")
		}
		if body, err = appendString(body, c.Will.Topic); err != nil {
			return nil, 0, wrap(err, "will topic")
		}
		body = appendBinary(body, c.Will.Payload)
	}
	if c.Username != nil {
		if body, err = appendString(body, *c.Username); err != nil {
			return nil, 0, wrap(err, "username")
		}
	}
	if c.Password != nil {
		body = appendBinary(body, c.Password)
	}
	return body, 0, nil
}

func (p *Packet) buildConnAck() ([]byte, uint8, error) {
	a := p.ConnAck
	if a == nil {
		return nil, 0, newError(CodeInvalidPacket, "CONNACK payload missing")
	}
	var body []byte
	var flags byte
	if a.SessionPresent {
		flags = 1
	}
	body = append(body, flags, byte(a.ReasonCode))
	var err error
	body, err = encodeProperties(body, a.Properties, ctxConnAck)
	if err != nil {
		return nil, 0, wrap(err, "connack properties")
	}
	return body, 0, nil
}

func (p *Packet) buildPublish() ([]byte, uint8, error) {
	pub := p.Publish
	if pub == nil {
		return nil, 0, newError(CodeInvalidPacket, "PUBLISH payload missing")
	}
	if pub.QoS > 2 {
		return nil, 0, ErrBadQoS
	}
	if pub.Dup && pub.QoS == 0 {
		return nil, 0, ErrDupOnQoS0
	}
	if pub.Topic == "" {
		return nil, 0, ErrEmptyTopic
	}
	for i := 0; i < len(pub.Topic); i++ {
		if pub.Topic[i] == '#' || pub.Topic[i] == '+' {
			return nil, 0, ErrWildcardTopic
		}
	}
	var body []byte
	var err error
	if body, err = appendString(body, pub.Topic); err != nil {
		return nil, 0, wrap(err, "publish topic")
	}
	if pub.QoS > 0 {
		if pub.PacketID == 0 {
			return nil, 0, ErrZeroPacketID
		}
		body = appendU16(body, pub.PacketID)
	}
	if body, err = encodeProperties(body, pub.Properties, ctxPublish); err != nil {
		return nil, 0, wrap(err, "publish properties")
	}
	body = append(body, pub.Payload...)

	var flags byte
	if pub.Dup {
		flags |= 0x08
	}
	flags |= pub.QoS << 1
	if pub.Retain {
		flags |= 0x01
	}
	return body, flags, nil
}

func (p *Packet) buildAck() ([]byte, uint8, error) {
	var a *Ack
	flags := uint8(0)
	switch p.Header.Type {
	case TypePubAck:
		a = p.PubAck
	case TypePubRec:
		a = p.PubRec
	case TypePubRel:
		a = p.PubRel
		flags = 0x02
	case TypePubComp:
		a = p.PubComp
	}
	if a == nil {
		return nil, 0, newError(CodeInvalidPacket, "ack payload missing")
	}
	if a.PacketID == 0 {
		return nil, 0, ErrZeroPacketID
	}
	var body []byte
	body = appendU16(body, a.PacketID)
	if a.ShortForm {
		return body, flags, nil
	}
	if !validAckReason(p.Header.Type, a.ReasonCode) {
		return nil, 0, newErrorf(CodeBadReasonCode, "reason code 0x%02X invalid for %s", byte(a.ReasonCode), p.Header.Type)
	}
	body = append(body, byte(a.ReasonCode))
	var err error
	body, err = encodeProperties(body, a.Properties, ctxAck)
	if err != nil {
		return nil, 0, wrap(err, "ack properties")
	}
	return body, flags, nil
}

func (p *Packet) buildSubscribe() ([]byte, uint8, error) {
	s := p.Subscribe
	if s == nil {
		return nil, 0, newError(CodeInvalidPacket, "SUBSCRIBE payload missing")
	}
	if s.PacketID == 0 {
		return nil, 0, ErrZeroPacketID
	}
	if len(s.Subscriptions) == 0 {
		return nil, 0, newError(CodeEmptySubscribeList, "SUBSCRIBE requires at least one filter")
	}
	var body []byte
	body = appendU16(body, s.PacketID)
	var err error
	body, err = encodeProperties(body, s.Properties, ctxSubscribe)
	if err != nil {
		return nil, 0, wrap(err, "subscribe properties")
	}
	for _, sub := range s.Subscriptions {
		if sub.QoS > 2 {
			return nil, 0, ErrBadQoS
		}
		if sub.RetainHandling == 3 {
			return nil, 0, newError(CodeBadRetainHandling, "retain handling 3 is reserved")
		}
		if body, err = appendString(body, sub.TopicFilter); err != nil {
			return nil, 0, wrap(err, "topic filter")
		}
		var opts byte
		opts |= sub.QoS
		if sub.NoLocal {
			opts |= 0x04
		}
		if sub.RetainAsPublished {
			opts |= 0x08
		}
		opts |= sub.RetainHandling << 4
		body = append(body, opts)
	}
	return body, 0x02, nil
}

func (p *Packet) buildSubAck() ([]byte, uint8, error) {
	s := p.SubAck
	if s == nil {
		return nil, 0, newError(CodeInvalidPacket, "SUBACK payload missing")
	}
	if s.PacketID == 0 {
		return nil, 0, ErrZeroPacketID
	}
	if len(s.ReasonCodes) == 0 {
		return nil, 0, newError(CodeInvalidPacket, "SUBACK requires at least one reason code")
	}
	var body []byte
	body = appendU16(body, s.PacketID)
	var err error
	body, err = encodeProperties(body, s.Properties, ctxSubAck)
	if err != nil {
		return nil, 0, wrap(err, "suback properties")
	}
	for _, rc := range s.ReasonCodes {
		if _, ok := validSubAckReasons[rc]; !ok {
			return nil, 0, newErrorf(CodeBadReasonCode, "SUBACK reason code 0x%02X is not defined", byte(rc))
		}
		body = append(body, byte(rc))
	}
	return body, 0, nil
}

func (p *Packet) buildUnsubscribe() ([]byte, uint8, error) {
	u := p.Unsubscribe
	if u == nil {
		return nil, 0, newError(CodeInvalidPacket, "UNSUBSCRIBE payload missing")
	}
	if u.PacketID == 0 {
		return nil, 0, ErrZeroPacketID
	}
	if len(u.TopicFilters) == 0 {
		return nil, 0, newError(CodeEmptySubscribeList, "UNSUBSCRIBE requires at least one filter")
	}
	var body []byte
	body = appendU16(body, u.PacketID)
	var err error
	body, err = encodeProperties(body, u.Properties, ctxUnsubscribe)
	if err != nil {
		return nil, 0, wrap(err, "unsubscribe properties")
	}
	for _, f := range u.TopicFilters {
		if body, err = appendString(body, f); err != nil {
			return nil, 0, wrap(err, "topic filter")
		}
	}
	return body, 0x02, nil
}

func (p *Packet) buildUnsubAck() ([]byte, uint8, error) {
	u := p.UnsubAck
	if u == nil {
		return nil, 0, newError(CodeInvalidPacket, "UNSUBACK payload missing")
	}
	if u.PacketID == 0 {
		return nil, 0, ErrZeroPacketID
	}
	if len(u.ReasonCodes) == 0 {
		return nil, 0, newError(CodeInvalidPacket, "UNSUBACK requires at least one reason code")
	}
	var body []byte
	body = appendU16(body, u.PacketID)
	var err error
	body, err = encodeProperties(body, u.Properties, ctxUnsubAck)
	if err != nil {
		return nil, 0, wrap(err, "unsuback properties")
	}
	for _, rc := range u.ReasonCodes {
		if _, ok := validUnsubAckReasons[rc]; !ok {
			return nil, 0, newErrorf(CodeBadReasonCode, "UNSUBACK reason code 0x%02X is not defined", byte(rc))
		}
		body = append(body, byte(rc))
	}
	return body, 0, nil
}

func (p *Packet) buildDisconnect() ([]byte, uint8, error) {
	d := p.Disconnect
	if d == nil {
		return nil, 0, newError(CodeInvalidPacket, "DISCONNECT payload missing")
	}
	if d.ShortForm {
		return nil, 0, nil
	}
	if _, ok := validDisconnectReasons[d.ReasonCode]; !ok {
		return nil, 0, newErrorf(CodeBadReasonCode, "DISCONNECT reason code 0x%02X is not defined", byte(d.ReasonCode))
	}
	body := []byte{byte(d.ReasonCode)}
	var err error
	body, err = encodeProperties(body, d.Properties, ctxDisconnect)
	if err != nil {
		return nil, 0, wrap(err, "disconnect properties")
	}
	return body, 0, nil
}

func (p *Packet) buildAuth() ([]byte, uint8, error) {
	a := p.Auth
	if a == nil {
		return nil, 0, newError(CodeInvalidPacket, "AUTH payload missing")
	}
	if a.ShortForm {
		return nil, 0, nil
	}
	if _, ok := validAuthReasons[a.ReasonCode]; !ok {
		return nil, 0, newErrorf(CodeBadReasonCode, "AUTH reason code 0x%02X is not defined", byte(a.ReasonCode))
	}
	body := []byte{byte(a.ReasonCode)}
	var err error
	body, err = encodeProperties(body, a.Properties, ctxAuth)
	if err != nil {
		return nil, 0, wrap(err, "auth properties")
	}
	return body, 0, nil
}
