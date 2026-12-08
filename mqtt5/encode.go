package mqtt5

// appendU16 writes a big-endian uint16.
func appendU16(dst []byte, v uint16) []byte {
	return append(dst, byte(v>>8), byte(v))
}

// appendU32 writes a big-endian uint32.
func appendU32(dst []byte, v uint32) []byte {
	return append(dst, byte(v>>24), byte(v>>16), byte(v>>8), byte(v))
}

// appendString writes a length-prefixed MQTT string after validating it.
func appendString(dst []byte, s string) ([]byte, error) {
	if err := validateMQTTString([]byte(s)); err != nil {
		return nil, err
	}
	dst = appendU16(dst, uint16(len(s)))
	return append(dst, s...), nil
}

// appendBinary writes a length-prefixed Binary Data field.
func appendBinary(dst []byte, b []byte) []byte {
	dst = appendU16(dst, uint16(len(b)))
	return append(dst, b...)
}

// validateProperties mirrors decode-time checks: allowed membership, value
// ranges and UTF-8 rules. It returns an *Error on the first violation.
func validateProperties(p *Properties, ctx propertyContext) error {
	if p == nil {
		return nil
	}
	allowed := allowedByContext[ctx]
	require := func(id uint16, present bool) error {
		if present && allowed&(1<<id) == 0 {
			return newErrorf(CodePropertyNotAllowed, "property %d not allowed here", id)
		}
		return nil
	}
	checkU8 := func(id uint16, v *uint8) error {
		if v == nil {
			return nil
		}
		if err := require(id, true); err != nil {
			return err
		}
		if *v > 1 {
			return newErrorf(CodeBadPropertyValue, "property %d must be 0 or 1, got %d", id, *v)
		}
		return nil
	}
	checkStr := func(id uint16, v *string) error {
		if v == nil {
			return nil
		}
		if err := require(id, true); err != nil {
			return err
		}
		return validateMQTTString([]byte(*v))
	}

	if p.PayloadFormatIndicator != nil {
		if err := checkU8(propPayloadFormatIndicator, p.PayloadFormatIndicator); err != nil {
			return err
		}
	}
	if err := require(propMessageExpiryInterval, p.MessageExpiryInterval != nil); err != nil {
		return err
	}
	if err := checkStr(propContentType, p.ContentType); err != nil {
		return err
	}
	if p.ResponseTopic != nil {
		if err := require(propResponseTopic, true); err != nil {
			return err
		}
		if *p.ResponseTopic == "" {
			return newError(CodeBadPropertyValue, "response topic must not be empty")
		}
		if err := validateMQTTString([]byte(*p.ResponseTopic)); err != nil {
			return err
		}
	}
	if err := require(propCorrelationData, p.CorrelationData != nil); err != nil {
		return err
	}
	for _, idv := range p.SubscriptionIdentifier {
		if allowed&(1<<propSubscriptionIdentifier) == 0 {
			return newErrorf(CodePropertyNotAllowed, "property %d not allowed here", propSubscriptionIdentifier)
		}
		if idv == 0 {
			return newError(CodeBadPropertyValue, "subscription identifier must be non-zero")
		}
		if idv > MaxVBI {
			return newError(CodeBadPropertyValue, "subscription identifier out of range")
		}
	}
	if err := require(propSessionExpiryInterval, p.SessionExpiryInterval != nil); err != nil {
		return err
	}
	if err := checkStr(propAssignedClientIdentifier, p.AssignedClientIdentifier); err != nil {
		return err
	}
	if err := require(propServerKeepAlive, p.ServerKeepAlive != nil); err != nil {
		return err
	}
	if err := checkStr(propAuthenticationMethod, p.AuthenticationMethod); err != nil {
		return err
	}
	if err := require(propAuthenticationData, p.AuthenticationData != nil); err != nil {
		return err
	}
	if err := checkU8(propRequestProblemInformation, p.RequestProblemInformation); err != nil {
		return err
	}
	if err := require(propWillDelayInterval, p.WillDelayInterval != nil); err != nil {
		return err
	}
	if err := checkU8(propRequestResponseInformation, p.RequestResponseInformation); err != nil {
		return err
	}
	if err := checkStr(propResponseInformation, p.ResponseInformation); err != nil {
		return err
	}
	if err := checkStr(propServerReference, p.ServerReference); err != nil {
		return err
	}
	if err := checkStr(propReasonString, p.ReasonString); err != nil {
		return err
	}
	if p.ReceiveMaximum != nil {
		if err := require(propReceiveMaximum, true); err != nil {
			return err
		}
		if *p.ReceiveMaximum == 0 {
			return newError(CodeBadPropertyValue, "receive maximum must be non-zero")
		}
	}
	if err := require(propTopicAliasMaximum, p.TopicAliasMaximum != nil); err != nil {
		return err
	}
	if p.TopicAlias != nil {
		if err := require(propTopicAlias, true); err != nil {
			return err
		}
		if *p.TopicAlias == 0 {
			return newError(CodeBadPropertyValue, "topic alias must be non-zero")
		}
	}
	if p.MaximumQoS != nil {
		if err := require(propMaximumQoS, true); err != nil {
			return err
		}
		if *p.MaximumQoS > 1 {
			return newErrorf(CodeBadPropertyValue, "maximum QoS must be 0 or 1, got %d", *p.MaximumQoS)
		}
	}
	if err := checkU8(propRetainAvailable, p.RetainAvailable); err != nil {
		return err
	}
	if len(p.UserProperty) > 0 {
		if err := require(propUserProperty, true); err != nil {
			return err
		}
		for _, up := range p.UserProperty {
			if err := validateMQTTString([]byte(up.Key)); err != nil {
				return err
			}
			if err := validateMQTTString([]byte(up.Value)); err != nil {
				return err
			}
		}
	}
	if p.MaximumPacketSize != nil {
		if err := require(propMaximumPacketSize, true); err != nil {
			return err
		}
		if *p.MaximumPacketSize == 0 {
			return newError(CodeBadPropertyValue, "maximum packet size must be non-zero")
		}
	}
	if err := checkU8(propWildcardSubscriptionAvailable, p.WildcardSubscriptionAvailable); err != nil {
		return err
	}
	if err := checkU8(propSubscriptionIdentifierAvailable, p.SubscriptionIdentifierAvailable); err != nil {
		return err
	}
	if err := checkU8(propSharedSubscriptionAvailable, p.SharedSubscriptionAvailable); err != nil {
		return err
	}
	return nil
}

// encodeProperties serializes p in ascending property-id order, which is
// canonical and round-trips through the decoder without information loss.
func encodeProperties(dst []byte, p *Properties, ctx propertyContext) ([]byte, error) {
	if err := validateProperties(p, ctx); err != nil {
		return nil, err
	}
	if p.Empty() {
		return appendVBI(dst, 0)
	}

	var body []byte
	var err error
	putU8 := func(id uint16, v uint8) { body = append(appendU16(body, id), v) }
	putU16p := func(id, v uint16) { body = appendU16(appendU16(body, id), v) }
	putU32p := func(id uint16, v uint32) { body = appendU32(appendU16(body, id), v) }
	putStr := func(id uint16, s string) error {
		body = appendU16(body, id)
		body, err = appendString(body, s)
		return err
	}
	putBin := func(id uint16, b []byte) { body = appendBinary(appendU16(body, id), b) }

	if p.PayloadFormatIndicator != nil {
		putU8(propPayloadFormatIndicator, *p.PayloadFormatIndicator)
	}
	if p.MessageExpiryInterval != nil {
		putU32p(propMessageExpiryInterval, *p.MessageExpiryInterval)
	}
	if p.ContentType != nil {
		if err = putStr(propContentType, *p.ContentType); err != nil {
			return nil, err
		}
	}
	if p.ResponseTopic != nil {
		if err = putStr(propResponseTopic, *p.ResponseTopic); err != nil {
			return nil, err
		}
	}
	if p.CorrelationData != nil {
		putBin(propCorrelationData, p.CorrelationData)
	}
	for _, idv := range p.SubscriptionIdentifier {
		body = appendU16(body, propSubscriptionIdentifier)
		body, err = appendVBI(body, idv)
		if err != nil {
			return nil, err
		}
	}
	if p.SessionExpiryInterval != nil {
		putU32p(propSessionExpiryInterval, *p.SessionExpiryInterval)
	}
	if p.AssignedClientIdentifier != nil {
		if err = putStr(propAssignedClientIdentifier, *p.AssignedClientIdentifier); err != nil {
			return nil, err
		}
	}
	if p.ServerKeepAlive != nil {
		putU16p(propServerKeepAlive, *p.ServerKeepAlive)
	}
	if p.AuthenticationMethod != nil {
		if err = putStr(propAuthenticationMethod, *p.AuthenticationMethod); err != nil {
			return nil, err
		}
	}
	if p.AuthenticationData != nil {
		putBin(propAuthenticationData, p.AuthenticationData)
	}
	if p.RequestProblemInformation != nil {
		putU8(propRequestProblemInformation, *p.RequestProblemInformation)
	}
	if p.WillDelayInterval != nil {
		putU32p(propWillDelayInterval, *p.WillDelayInterval)
	}
	if p.RequestResponseInformation != nil {
		putU8(propRequestResponseInformation, *p.RequestResponseInformation)
	}
	if p.ResponseInformation != nil {
		if err = putStr(propResponseInformation, *p.ResponseInformation); err != nil {
			return nil, err
		}
	}
	if p.ServerReference != nil {
		if err = putStr(propServerReference, *p.ServerReference); err != nil {
			return nil, err
		}
	}
	if p.ReasonString != nil {
		if err = putStr(propReasonString, *p.ReasonString); err != nil {
			return nil, err
		}
	}
	if p.ReceiveMaximum != nil {
		putU16p(propReceiveMaximum, *p.ReceiveMaximum)
	}
	if p.TopicAliasMaximum != nil {
		putU16p(propTopicAliasMaximum, *p.TopicAliasMaximum)
	}
	if p.TopicAlias != nil {
		putU16p(propTopicAlias, *p.TopicAlias)
	}
	if p.MaximumQoS != nil {
		putU8(propMaximumQoS, *p.MaximumQoS)
	}
	if p.RetainAvailable != nil {
		putU8(propRetainAvailable, *p.RetainAvailable)
	}
	for _, up := range p.UserProperty {
		body = appendU16(body, propUserProperty)
		if body, err = appendString(body, up.Key); err != nil {
			return nil, err
		}
		if body, err = appendString(body, up.Value); err != nil {
			return nil, err
		}
	}
	if p.MaximumPacketSize != nil {
		putU32p(propMaximumPacketSize, *p.MaximumPacketSize)
	}
	if p.WildcardSubscriptionAvailable != nil {
		putU8(propWildcardSubscriptionAvailable, *p.WildcardSubscriptionAvailable)
	}
	if p.SubscriptionIdentifierAvailable != nil {
		putU8(propSubscriptionIdentifierAvailable, *p.SubscriptionIdentifierAvailable)
	}
	if p.SharedSubscriptionAvailable != nil {
		putU8(propSharedSubscriptionAvailable, *p.SharedSubscriptionAvailable)
	}

	dst, err = appendVBI(dst, uint32(len(body)))
	if err != nil {
		return nil, err
	}
	return append(dst, body...), nil
}
