package mqtt5

// Decode parses exactly one complete MQTT 5.0 packet from the front of b.
// On success it returns the packet and the number of bytes consumed; the
// caller advances its buffer by that amount.
//
// ErrTruncated (ErrorCode(err) == CodeTruncated) means b does not yet hold
// a full packet; every other error is a hard protocol violation. Decode
// never panics on adversarial input.
func Decode(b []byte) (*Packet, int, error) {
	if len(b) == 0 {
		return nil, 0, ErrTruncated
	}
	first := b[0]
	pType := PacketType(first >> 4)
	flags := first & 0x0F
	if pType < TypeConnect || pType > TypeAuth {
		return nil, 0, ErrBadPacketType
	}

	rem, n, err := decodeVBI(b[1:])
	if err != nil {
		return nil, 0, err
	}
	total := 1 + n + int(rem)
	if uint64(rem) > uint64(len(b)-1-n) {
		return nil, 0, ErrTruncated
	}

	if err := validateFixedFlags(pType, flags); err != nil {
		return nil, 0, err
	}

	body := &cursor{buf: b[1+n : total]}
	p := &Packet{Header: FixedHeader{Type: pType, Flags: flags, RemainingLength: rem}}

	switch pType {
	case TypeConnect:
		err = decodeConnect(body, p)
	case TypeConnAck:
		err = decodeConnAck(body, p)
	case TypePublish:
		err = decodePublish(body, p)
	case TypePubAck, TypePubRec, TypePubRel, TypePubComp:
		err = decodeAck(body, p, pType)
	case TypeSubscribe:
		err = decodeSubscribe(body, p)
	case TypeSubAck:
		err = decodeSubAck(body, p)
	case TypeUnsubscribe:
		err = decodeUnsubscribe(body, p)
	case TypeUnsubAck:
		err = decodeUnsubAck(body, p)
	case TypePingReq, TypePingResp:
		if body.remaining() != 0 {
			err = newErrorf(CodeInvalidPacket, "%s must have zero remaining length", pType)
		} else if pType == TypePingReq {
			p.PingReq = &struct{}{}
		} else {
			p.PingResp = &struct{}{}
		}
	case TypeDisconnect:
		err = decodeDisconnect(body, p)
	case TypeAuth:
		err = decodeAuth(body, p)
	default:
		err = ErrBadPacketType
	}
	if err != nil {
		return nil, 0, err
	}
	if body.remaining() != 0 {
		return nil, 0, ErrTrailingData
	}
	return p, total, nil
}

func validateFixedFlags(t PacketType, flags uint8) error {
	switch t {
	case TypePublish:
		if flags&0x06 == 0x06 { // QoS == 3 is reserved
			return newError(CodeBadQoS, "PUBLISH QoS 3 is reserved")
		}
		if flags&0x08 != 0 && flags&0x06 == 0 { // DUP set while QoS 0
			return ErrDupOnQoS0
		}
		return nil
	case TypePubRel, TypeSubscribe, TypeUnsubscribe:
		if flags != 0x02 {
			return ErrBadFixedHeaderFlags
		}
		return nil
	default:
		if flags != 0 {
			return ErrBadFixedHeaderFlags
		}
		return nil
	}
}

func decodeConnect(c *cursor, p *Packet) error {
	name, err := c.mqttString()
	if err != nil {
		return wrap(err, "connect protocol name")
	}
	if name != "MQTT" {
		return ErrBadProtocolName
	}
	level, err := c.byte()
	if err != nil {
		return err
	}
	if level != 5 {
		return ErrBadProtocolLevel
	}
	flagByte, err := c.byte()
	if err != nil {
		return err
	}
	if flagByte&0x01 != 0 {
		return newError(CodeBadConnectFlags, "CONNECT reserved flag bit must be 0")
	}
	cleanStart := flagByte&0x02 != 0
	willFlag := flagByte&0x04 != 0
	willQoS := (flagByte >> 3) & 0x03
	willRetain := flagByte&0x20 != 0
	passwordFlag := flagByte&0x40 != 0
	usernameFlag := flagByte&0x80 != 0

	if !willFlag && (willRetain || willQoS != 0) {
		return newError(CodeBadConnectFlags, "will QoS/retain set without will flag")
	}
	if willQoS > 2 {
		return newError(CodeBadQoS, "will QoS 3 is reserved")
	}

	keepAlive, err := c.u16()
	if err != nil {
		return err
	}
	props, err := decodeProperties(c, ctxConnect)
	if err != nil {
		return wrap(err, "connect properties")
	}
	clientID, err := c.mqttString()
	if err != nil {
		return wrap(err, "client id")
	}

	cp := &Connect{
		CleanStart: cleanStart,
		KeepAlive:  keepAlive,
		ClientID:   clientID,
		Properties: props,
	}

	if willFlag {
		willProps, err := decodeProperties(c, ctxWill)
		if err != nil {
			return wrap(err, "will properties")
		}
		willTopic, err := c.mqttString()
		if err != nil {
			return wrap(err, "will topic")
		}
		willPayload, err := c.binary()
		if err != nil {
			return wrap(err, "will payload")
		}
		cp.Will = &Will{
			QoS:        willQoS,
			Retain:     willRetain,
			Topic:      willTopic,
			Payload:    willPayload,
			Properties: willProps,
		}
	}

	if usernameFlag {
		u, err := c.mqttString()
		if err != nil {
			return wrap(err, "username")
		}
		cp.Username = &u
	}
	if passwordFlag {
		pw, err := c.binary()
		if err != nil {
			return wrap(err, "password")
		}
		cp.Password = pw
	}
	p.Connect = cp
	return nil
}

func decodeConnAck(c *cursor, p *Packet) error {
	ackFlags, err := c.byte()
	if err != nil {
		return err
	}
	if ackFlags&0xFE != 0 {
		return ErrBadAckFlags
	}
	code, err := c.byte()
	if err != nil {
		return err
	}
	props, err := decodeProperties(c, ctxConnAck)
	if err != nil {
		return wrap(err, "connack properties")
	}
	p.ConnAck = &ConnAck{
		SessionPresent: ackFlags&0x01 != 0,
		ReasonCode:     ReasonCode(code),
		Properties:     props,
	}
	return nil
}

func decodePublish(c *cursor, p *Packet) error {
	topic, err := c.mqttString()
	if err != nil {
		return wrap(err, "publish topic")
	}
	if topic == "" {
		return ErrEmptyTopic
	}
	for i := 0; i < len(topic); i++ {
		if topic[i] == '#' || topic[i] == '+' {
			return ErrWildcardTopic
		}
	}
	h := p.Header
	pub := &Publish{
		Dup:    h.Dup(),
		QoS:    h.QoS(),
		Retain: h.Retain(),
		Topic:  topic,
	}
	if pub.QoS > 0 {
		id, err := c.u16()
		if err != nil {
			return err
		}
		if id == 0 {
			return ErrZeroPacketID
		}
		pub.PacketID = id
	}
	props, err := decodeProperties(c, ctxPublish)
	if err != nil {
		return wrap(err, "publish properties")
	}
	pub.Properties = props
	rest, err := c.raw(c.remaining())
	if err != nil {
		return err
	}
	pub.Payload = rest
	p.Publish = pub
	return nil
}
