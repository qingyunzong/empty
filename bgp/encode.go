package bgp

import (
	"encoding/binary"
	"errors"
	"fmt"
)

// ErrMessageTooLarge indicates that an encoded PDU exceeds RFC 4271's
// 4096-octet BGP message limit.
var ErrMessageTooLarge = errors.New("bgp: encoded message exceeds 4096 octets")

// AppendWire appends the complete BGP PDU to dst and returns the resulting
// slice.  The method performs all wire-length and prefix bounds checks.
func (m *Message) AppendWire(dst []byte) ([]byte, error) {
	if m == nil {
		return nil, errors.New("bgp: cannot encode nil message")
	}
	switch m.Type {
	case TypeOpen:
		return appendOpenWire(dst, m.Open)
	case TypeUpdate:
		return appendUpdateWire(dst, m.Update)
	case TypeNotification:
		return appendNotificationWire(dst, m.Notification)
	case TypeKeepalive:
		return appendHeader(dst, TypeKeepalive, HeaderSize), nil
	default:
		return nil, fmt.Errorf("bgp: unsupported message type %d", m.Type)
	}
}

// Encode returns the complete BGP PDU.
func (m *Message) Encode() ([]byte, error) { return m.AppendWire(nil) }

// Encode returns the OPEN PDU for this message body.
func (o *OpenMessage) Encode() ([]byte, error) { return appendOpenWire(nil, o) }

// Encode returns the UPDATE PDU for this message body.
func (u *UpdateMessage) Encode() ([]byte, error) { return appendUpdateWire(nil, u) }

// Encode returns the NOTIFICATION PDU for this message body.
func (n *NotificationMessage) Encode() ([]byte, error) {
	return appendNotificationWire(nil, n)
}

func appendOpenWire(dst []byte, o *OpenMessage) ([]byte, error) {
	if o == nil {
		return nil, errors.New("bgp: nil OPEN message")
	}

	var parameters []byte
	if len(o.Parameters) > 0 {
		for _, parameter := range o.Parameters {
			if len(parameter.Value) > 255 {
				return nil, errors.New("bgp: OPEN parameter value exceeds 255 octets")
			}
			parameters = append(parameters, parameter.Type, byte(len(parameter.Value)))
			parameters = append(parameters, parameter.Value...)
		}
	} else {
		caps := append([]Capability(nil), o.Capabilities...)
		if o.FourOctetASN != 0 && !hasCapabilityCode(caps, CapFourOctetASN) {
			caps = append(caps, Capability{
				Code:  CapFourOctetASN,
				Value: binary.BigEndian.AppendUint32(nil, o.FourOctetASN),
			})
		}
		if len(caps) > 0 {
			var capabilityBytes []byte
			for _, capability := range caps {
				if len(capability.Value) > 255 {
					return nil, errors.New("bgp: capability value exceeds 255 octets")
				}
				capabilityBytes = append(capabilityBytes, capability.Code, byte(len(capability.Value)))
				capabilityBytes = append(capabilityBytes, capability.Value...)
			}
			if len(capabilityBytes) > 255 {
				return nil, errors.New("bgp: Capabilities parameter exceeds 255 octets")
			}
			parameters = append(parameters, 2, byte(len(capabilityBytes)))
			parameters = append(parameters, capabilityBytes...)
		}
	}
	if len(parameters) > 255 {
		return nil, errors.New("bgp: OPEN Optional Parameters exceed 255 octets")
	}

	version := o.Version
	if version == 0 {
		version = 4
	}
	myAS := o.MyAS
	if o.FourOctetASN > 0xffff && myAS == 0 {
		myAS = ASTrans
	}

	dst = appendHeader(dst, TypeOpen, 0)
	dst = append(dst, version)
	dst = binary.BigEndian.AppendUint16(dst, myAS)
	dst = binary.BigEndian.AppendUint16(dst, o.HoldTime)
	dst = append(dst, o.RouterID[:]...)
	dst = append(dst, byte(len(parameters)))
	dst = append(dst, parameters...)
	if len(dst) > MaxMessageSize {
		return dst, ErrMessageTooLarge
	}
	binary.BigEndian.PutUint16(dst[16:18], uint16(len(dst)))
	return dst, nil
}

func hasCapabilityCode(caps []Capability, code uint8) bool {
	for _, capability := range caps {
		if capability.Code == code {
			return true
		}
	}
	return false
}

func appendNotificationWire(dst []byte, n *NotificationMessage) ([]byte, error) {
	if n == nil {
		return nil, errors.New("bgp: nil NOTIFICATION message")
	}
	dst = appendHeader(dst, TypeNotification, 0)
	dst = append(dst, n.Code, n.Subcode)
	dst = append(dst, n.Data...)
	if len(dst) > MaxMessageSize {
		return dst, ErrMessageTooLarge
	}
	binary.BigEndian.PutUint16(dst[16:18], uint16(len(dst)))
	return dst, nil
}

// NotificationMessage is a decoded or encodable BGP NOTIFICATION.
type NotificationMessage struct {
	Code    uint8
	Subcode uint8
	Data    []byte
}

func decodeNotification(data []byte) *NotificationMessage {
	return &NotificationMessage{
		Code:    data[HeaderSize],
		Subcode: data[HeaderSize+1],
		Data:    data[HeaderSize+2:],
	}
}

func appendUpdateWire(dst []byte, u *UpdateMessage) ([]byte, error) {
	if u == nil {
		return nil, errors.New("bgp: nil UPDATE message")
	}

	dst = appendHeader(dst, TypeUpdate, 0)
	withdrawnLengthPosition := len(dst)
	dst = binary.BigEndian.AppendUint16(dst, 0)
	for _, prefix := range u.WithdrawnRoutes {
		var err error
		dst, err = appendLegacyPrefix(dst, prefix)
		if err != nil {
			return nil, err
		}
	}
	withdrawnLength := len(dst) - withdrawnLengthPosition - 2
	if withdrawnLength > 0xffff {
		return nil, errors.New("bgp: Withdrawn Routes length exceeds 65535")
	}
	binary.BigEndian.PutUint16(dst[withdrawnLengthPosition:withdrawnLengthPosition+2], uint16(withdrawnLength))

	attributeLengthPosition := len(dst)
	dst = binary.BigEndian.AppendUint16(dst, 0)
	attributeBlock, err := encodeUpdateAttributeBlock(u)
	if err != nil {
		return nil, err
	}
	dst = append(dst, attributeBlock...)
	if len(attributeBlock) > 0xffff {
		return nil, errors.New("bgp: Total Path Attribute Length exceeds 65535")
	}
	binary.BigEndian.PutUint16(dst[attributeLengthPosition:attributeLengthPosition+2], uint16(len(attributeBlock)))

	for _, prefix := range u.NLRI {
		dst, err = appendLegacyPrefix(dst, prefix)
		if err != nil {
			return nil, err
		}
	}
	if len(dst) > MaxMessageSize {
		return dst, ErrMessageTooLarge
	}
	binary.BigEndian.PutUint16(dst[16:18], uint16(len(dst)))
	return dst, nil
}

func appendLegacyPrefix(dst []byte, prefix Prefix) ([]byte, error) {
	if prefix.Bits > 32 {
		return nil, fmt.Errorf("bgp: IPv4 prefix length %d exceeds 32", prefix.Bits)
	}
	if len(prefix.Bytes) != prefixByteLength(prefix.Bits) {
		return nil, fmt.Errorf("bgp: prefix /%d has %d address octets, expected %d",
			prefix.Bits, len(prefix.Bytes), prefixByteLength(prefix.Bits))
	}
	dst = append(dst, prefix.Bits)
	return append(dst, prefix.Bytes...), nil
}

func appendMPPrefix(dst []byte, prefix Prefix, afi uint16) ([]byte, error) {
	maxBits, _ := addressPrefixLimits(afi)
	if maxBits != 0 && prefix.Bits > maxBits {
		return nil, fmt.Errorf("bgp: prefix length %d exceeds %d for AFI %d", prefix.Bits, maxBits, afi)
	}
	if len(prefix.Bytes) != prefixByteLength(prefix.Bits) {
		return nil, fmt.Errorf("bgp: prefix /%d has %d address octets, expected %d",
			prefix.Bits, len(prefix.Bytes), prefixByteLength(prefix.Bits))
	}
	dst = append(dst, prefix.Bits)
	return append(dst, prefix.Bytes...), nil
}

func encodeUpdateAttributeBlock(u *UpdateMessage) ([]byte, error) {
	var block []byte
	if len(u.Attributes) > 0 {
		for i := range u.Attributes {
			attr := &u.Attributes[i]
			var err error
			block, err = appendAttributeTLV(block, attr.Flags, attr.Type, attr.Value)
			if err != nil {
				return nil, err
			}
		}
		return block, nil
	}

	var err error
	if u.HasOrigin {
		block, err = appendAttributeTLV(block, AttrFlagTransitive, AttrOrigin, []byte{u.Origin})
		if err != nil {
			return nil, err
		}
	}
	if u.ASPath != nil {
		value, err := u.ASPath.Append(nil)
		if err != nil {
			return nil, err
		}
		block, err = appendAttributeTLV(block, AttrFlagTransitive, AttrASPath, value)
		if err != nil {
			return nil, err
		}
	}
	if len(u.NextHop) == 4 {
		block, err = appendAttributeTLV(block, AttrFlagTransitive, AttrNextHop, u.NextHop)
		if err != nil {
			return nil, err
		}
	}
	if u.HasMED {
		value := binary.BigEndian.AppendUint32(nil, u.MED)
		block, err = appendAttributeTLV(block, AttrFlagOptional, AttrMED, value)
		if err != nil {
			return nil, err
		}
	}
	if u.HasLocalPref {
		value := binary.BigEndian.AppendUint32(nil, u.LocalPref)
		block, err = appendAttributeTLV(block, AttrFlagTransitive, AttrLocalPref, value)
		if err != nil {
			return nil, err
		}
	}
	if u.AtomicAggregate {
		block, err = appendAttributeTLV(block, AttrFlagTransitive, AttrAtomicAggregate, nil)
		if err != nil {
			return nil, err
		}
	}
	if u.Aggregator != nil {
		value, err := appendAggregatorValue(nil, u.Aggregator)
		if err != nil {
			return nil, err
		}
		block, err = appendAttributeTLV(block, AttrFlagOptional|AttrFlagTransitive, AttrAggregator, value)
		if err != nil {
			return nil, err
		}
	}
	if len(u.Communities) > 0 {
		value := make([]byte, 0, 4*len(u.Communities))
		for _, community := range u.Communities {
			value = binary.BigEndian.AppendUint32(value, community)
		}
		block, err = appendAttributeTLV(block, AttrFlagOptional|AttrFlagTransitive, AttrCommunities, value)
		if err != nil {
			return nil, err
		}
	}
	if u.MPReach != nil {
		value, err := appendMPReachValue(nil, u.MPReach)
		if err != nil {
			return nil, err
		}
		block, err = appendAttributeTLV(block, AttrFlagOptional|AttrFlagTransitive, AttrMPReachNLRI, value)
		if err != nil {
			return nil, err
		}
	}
	if u.MPUnreach != nil {
		value, err := appendMPUnreachValue(nil, u.MPUnreach)
		if err != nil {
			return nil, err
		}
		block, err = appendAttributeTLV(block, AttrFlagOptional|AttrFlagTransitive, AttrMPUnreachNLRI, value)
		if err != nil {
			return nil, err
		}
	}
	return block, nil
}

func appendAttributeTLV(dst []byte, flags, attributeType uint8, value []byte) ([]byte, error) {
	if len(value) > 0xffff {
		return nil, fmt.Errorf("bgp: attribute %d value length %d exceeds 65535", attributeType, len(value))
	}
	if flags&AttrFlagExtendedLength != 0 || len(value) > 255 {
		flags |= AttrFlagExtendedLength
		dst = append(dst, flags, attributeType)
		dst = binary.BigEndian.AppendUint16(dst, uint16(len(value)))
	} else {
		dst = append(dst, flags, attributeType, uint8(len(value)))
	}
	return append(dst, value...), nil
}

// Append appends the encoded AS_PATH value.
func (p *ASPath) Append(dst []byte) ([]byte, error) {
	if p == nil {
		return dst, nil
	}
	width := p.Width
	if width == 0 {
		width = 4
	}
	for _, segment := range p.Segments {
		if len(segment.ASNs) > 255 {
			return nil, errors.New("bgp: AS_PATH segment contains more than 255 ASes")
		}
		dst = append(dst, segment.Type, byte(len(segment.ASNs)))
		for _, asn := range segment.ASNs {
			if width == 2 {
				if asn > 0xffff {
					return nil, fmt.Errorf("bgp: ASN %d does not fit two octets", asn)
				}
				dst = binary.BigEndian.AppendUint16(dst, uint16(asn))
			} else {
				dst = binary.BigEndian.AppendUint32(dst, asn)
			}
		}
	}
	return dst, nil
}

func appendAggregatorValue(dst []byte, agg *Aggregator) ([]byte, error) {
	if agg == nil {
		return dst, nil
	}
	if agg.FourByte || agg.ASN > 0xffff {
		dst = binary.BigEndian.AppendUint32(dst, agg.ASN)
	} else {
		dst = binary.BigEndian.AppendUint16(dst, uint16(agg.ASN))
	}
	return append(dst, agg.RouterID[:]...), nil
}

func appendMPReachValue(dst []byte, mp *MPNLRI) ([]byte, error) {
	if mp == nil {
		return dst, nil
	}
	if len(mp.NextHop) > 255 {
		return nil, errors.New("bgp: MP_REACH next hop exceeds 255 octets")
	}
	dst = binary.BigEndian.AppendUint16(dst, mp.AFI)
	dst = append(dst, mp.SAFI, byte(len(mp.NextHop)))
	dst = append(dst, mp.NextHop...)
	dst = append(dst, mp.Reserved)
	for _, prefix := range mp.NLRI {
		var err error
		dst, err = appendMPPrefix(dst, prefix, mp.AFI)
		if err != nil {
			return nil, err
		}
	}
	return dst, nil
}

func appendMPUnreachValue(dst []byte, mp *MPNLRI) ([]byte, error) {
	if mp == nil {
		return dst, nil
	}
	var withdrawn []byte
	for _, prefix := range mp.Withdrawn {
		var err error
		withdrawn, err = appendMPPrefix(withdrawn, prefix, mp.AFI)
		if err != nil {
			return nil, err
		}
	}
	if len(withdrawn) > 0xffff {
		return nil, errors.New("bgp: MP_UNREACH withdrawn routes exceed 65535 octets")
	}
	dst = binary.BigEndian.AppendUint16(dst, mp.AFI)
	dst = append(dst, mp.SAFI)
	dst = binary.BigEndian.AppendUint16(dst, uint16(len(withdrawn)))
	return append(dst, withdrawn...), nil
}
