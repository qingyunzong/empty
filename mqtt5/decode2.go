package mqtt5

// validAckReason reports whether code is defined for the four
// acknowledgement packet families (spec tables 3-4..3-7).
func validAckReason(t PacketType, code ReasonCode) bool {
	shared := map[ReasonCode]struct{}{
		ReasonSuccess:                     {},
		ReasonUnspecifiedError:            {},
		ReasonMalformedPacket:             {},
		ReasonProtocolError:               {},
		ReasonImplementationSpecificError: {},
		ReasonNotAuthorized:               {},
		ReasonServerUnavailable:           {},
		ReasonServerBusy:                  {},
		ReasonBanned:                      {},
		ReasonPacketIdentifierInUse:       {},
		ReasonPacketIdentifierNotFound:    {},
		ReasonQuotaExceeded:               {},
		ReasonAdministrativeAction:        {},
	}
	if _, ok := shared[code]; ok {
		return true
	}
	switch t {
	case TypePubAck, TypePubRec:
		switch code {
		case ReasonTopicNameInvalid, ReasonReceiveMaximumExceeded,
			ReasonTopicAliasInvalid, ReasonPacketTooLarge,
			ReasonMessageRateTooHigh, ReasonPayloadFormatInvalid:
			return true
		}
	}
	return false
}

func decodeAck(c *cursor, p *Packet, t PacketType) error {
	id, err := c.u16()
	if err != nil {
		return err
	}
	if id == 0 {
		return ErrZeroPacketID
	}
	a := &Ack{PacketID: id, ShortForm: c.remaining() == 0}
	if !a.ShortForm {
		rc, err := c.byte()
		if err != nil {
			return err
		}
		a.ReasonCode = ReasonCode(rc)
		if !validAckReason(t, a.ReasonCode) {
			return newErrorf(CodeBadReasonCode, "reason code 0x%02X invalid for %s", byte(rc), t)
		}
		props, err := decodeProperties(c, ctxAck)
		if err != nil {
			return wrap(err, "ack properties")
		}
		a.Properties = props
	}
	switch t {
	case TypePubAck:
		p.PubAck = a
	case TypePubRec:
		p.PubRec = a
	case TypePubRel:
		p.PubRel = a
	case TypePubComp:
		p.PubComp = a
	}
	return nil
}

func decodeSubscribe(c *cursor, p *Packet) error {
	id, err := c.u16()
	if err != nil {
		return err
	}
	if id == 0 {
		return ErrZeroPacketID
	}
	props, err := decodeProperties(c, ctxSubscribe)
	if err != nil {
		return wrap(err, "subscribe properties")
	}
	var subs []Subscription
	for c.remaining() > 0 {
		filter, err := c.mqttString()
		if err != nil {
			return wrap(err, "topic filter")
		}
		opts, err := c.byte()
		if err != nil {
			return err
		}
		if opts&0xC0 != 0 {
			return newError(CodeBadSubscribeOptions, "SUBSCRIBE reserved option bits must be 0")
		}
		qos := opts & 0x03
		if qos > 2 {
			return ErrBadQoS
		}
		retainHandling := (opts >> 4) & 0x03
		if retainHandling == 3 {
			return newError(CodeBadRetainHandling, "SUBSCRIBE retain handling 3 is reserved")
		}
		subs = append(subs, Subscription{
			TopicFilter:       filter,
			QoS:               qos,
			NoLocal:           opts&0x04 != 0,
			RetainAsPublished: opts&0x08 != 0,
			RetainHandling:    retainHandling,
		})
	}
	if len(subs) == 0 {
		return newError(CodeEmptySubscribeList, "SUBSCRIBE requires at least one filter")
	}
	p.Subscribe = &Subscribe{PacketID: id, Subscriptions: subs, Properties: props}
	return nil
}

var validSubAckReasons = map[ReasonCode]struct{}{
	ReasonGrantedQoS0:                         {},
	ReasonGrantedQoS1:                         {},
	ReasonGrantedQoS2:                         {},
	ReasonUnspecifiedError:                    {},
	ReasonImplementationSpecificError:         {},
	ReasonNotAuthorized:                       {},
	ReasonTopicFilterInvalid:                  {},
	ReasonPacketIdentifierInUse:               {},
	ReasonQuotaExceeded:                       {},
	ReasonSharedSubscriptionsNotSupported:     {},
	ReasonSubscriptionIdentifiersNotSupported: {},
	ReasonWildcardSubscriptionsNotSupported:   {},
}

func decodeSubAck(c *cursor, p *Packet) error {
	id, err := c.u16()
	if err != nil {
		return err
	}
	if id == 0 {
		return ErrZeroPacketID
	}
	props, err := decodeProperties(c, ctxSubAck)
	if err != nil {
		return wrap(err, "suback properties")
	}
	codes := make([]ReasonCode, 0, c.remaining())
	for c.remaining() > 0 {
		rc, err := c.byte()
		if err != nil {
			return err
		}
		if _, ok := validSubAckReasons[ReasonCode(rc)]; !ok {
			return newErrorf(CodeBadReasonCode, "SUBACK reason code 0x%02X is not defined", rc)
		}
		codes = append(codes, ReasonCode(rc))
	}
	if len(codes) == 0 {
		return newError(CodeInvalidPacket, "SUBACK requires at least one reason code")
	}
	p.SubAck = &SubAck{PacketID: id, ReasonCodes: codes, Properties: props}
	return nil
}

func decodeUnsubscribe(c *cursor, p *Packet) error {
	id, err := c.u16()
	if err != nil {
		return err
	}
	if id == 0 {
		return ErrZeroPacketID
	}
	props, err := decodeProperties(c, ctxUnsubscribe)
	if err != nil {
		return wrap(err, "unsubscribe properties")
	}
	var filters []string
	for c.remaining() > 0 {
		f, err := c.mqttString()
		if err != nil {
			return wrap(err, "topic filter")
		}
		filters = append(filters, f)
	}
	if len(filters) == 0 {
		return newError(CodeEmptySubscribeList, "UNSUBSCRIBE requires at least one filter")
	}
	p.Unsubscribe = &Unsubscribe{PacketID: id, TopicFilters: filters, Properties: props}
	return nil
}

var validUnsubAckReasons = map[ReasonCode]struct{}{
	ReasonSuccess:                     {},
	ReasonNoSubscriptionExisted:       {},
	ReasonUnspecifiedError:            {},
	ReasonImplementationSpecificError: {},
	ReasonNotAuthorized:               {},
	ReasonTopicFilterInvalid:          {},
	ReasonPacketIdentifierInUse:       {},
}

func decodeUnsubAck(c *cursor, p *Packet) error {
	id, err := c.u16()
	if err != nil {
		return err
	}
	if id == 0 {
		return ErrZeroPacketID
	}
	if c.remaining() == 0 {
		return newError(CodeInvalidPacket, "UNSUBACK requires property length and reason codes")
	}
	props, err := decodeProperties(c, ctxUnsubAck)
	if err != nil {
		return wrap(err, "unsuback properties")
	}
	codes := make([]ReasonCode, 0, c.remaining())
	for c.remaining() > 0 {
		rc, err := c.byte()
		if err != nil {
			return err
		}
		if _, ok := validUnsubAckReasons[ReasonCode(rc)]; !ok {
			return newErrorf(CodeBadReasonCode, "UNSUBACK reason code 0x%02X is not defined", rc)
		}
		codes = append(codes, ReasonCode(rc))
	}
	if len(codes) == 0 {
		return newError(CodeInvalidPacket, "UNSUBACK requires at least one reason code")
	}
	p.UnsubAck = &UnsubAck{PacketID: id, ReasonCodes: codes, Properties: props}
	return nil
}

var validDisconnectReasons = map[ReasonCode]struct{}{
	ReasonNormalDisconnection:                 {},
	ReasonDisconnectWithWillMessage:           {},
	ReasonUnspecifiedError:                    {},
	ReasonMalformedPacket:                     {},
	ReasonProtocolError:                       {},
	ReasonImplementationSpecificError:         {},
	ReasonNotAuthorized:                       {},
	ReasonServerBusy:                          {},
	ReasonServerShuttingDown:                  {},
	ReasonKeepAliveTimeout:                    {},
	ReasonSessionTakenOver:                    {},
	ReasonTopicFilterInvalid:                  {},
	ReasonTopicNameInvalid:                    {},
	ReasonReceiveMaximumExceeded:              {},
	ReasonTopicAliasInvalid:                   {},
	ReasonPacketTooLarge:                      {},
	ReasonMessageRateTooHigh:                  {},
	ReasonQuotaExceeded:                       {},
	ReasonAdministrativeAction:                {},
	ReasonPayloadFormatInvalid:                {},
	ReasonRetainNotSupported:                  {},
	ReasonQoSNotSupported:                     {},
	ReasonUseAnotherServer:                    {},
	ReasonServerMoved:                         {},
	ReasonConnectionRateExceeded:              {},
	ReasonMaximumConnectTime:                  {},
	ReasonSharedSubscriptionsNotSupported:     {},
	ReasonSubscriptionIdentifiersNotSupported: {},
	ReasonWildcardSubscriptionsNotSupported:   {},
}

func decodeDisconnect(c *cursor, p *Packet) error {
	d := &Disconnect{ShortForm: c.remaining() == 0}
	if d.ShortForm {
		d.ReasonCode = ReasonNormalDisconnection
		p.Disconnect = d
		return nil
	}
	rc, err := c.byte()
	if err != nil {
		return err
	}
	d.ReasonCode = ReasonCode(rc)
	if _, ok := validDisconnectReasons[d.ReasonCode]; !ok {
		return newErrorf(CodeBadReasonCode, "DISCONNECT reason code 0x%02X is not defined", rc)
	}
	props, err := decodeProperties(c, ctxDisconnect)
	if err != nil {
		return wrap(err, "disconnect properties")
	}
	d.Properties = props
	p.Disconnect = d
	return nil
}

var validAuthReasons = map[ReasonCode]struct{}{
	ReasonSuccess:                {},
	ReasonContinueAuthentication: {},
	ReasonReAuthenticate:         {},
}

func decodeAuth(c *cursor, p *Packet) error {
	a := &Auth{ShortForm: c.remaining() == 0}
	if a.ShortForm {
		a.ReasonCode = ReasonSuccess
		p.Auth = a
		return nil
	}
	rc, err := c.byte()
	if err != nil {
		return err
	}
	a.ReasonCode = ReasonCode(rc)
	if _, ok := validAuthReasons[a.ReasonCode]; !ok {
		return newErrorf(CodeBadReasonCode, "AUTH reason code 0x%02X is not defined", rc)
	}
	props, err := decodeProperties(c, ctxAuth)
	if err != nil {
		return wrap(err, "auth properties")
	}
	a.Properties = props
	p.Auth = a
	return nil
}
