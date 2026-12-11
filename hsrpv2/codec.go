package hsrpv2

import "encoding/binary"

// Marshal validates and serializes an HSRP v2 message. It never mutates msg
// and allocates a fresh slice, so concurrent callers cannot share state.
func Marshal(msg *Message) ([]byte, error) {
	if msg == nil {
		return nil, ErrNilMessage
	}
	if err := msg.validate(); err != nil {
		return nil, err
	}

	buf := make([]byte, HeaderLength, HeaderLength+GroupStateTLVLength+tlvHeaderLength+maxAuthValueLength(msg.Auth))
	h := msg.Header
	buf[0] = (Version2 << 4) | (uint8(h.Opcode) & 0x0f)
	buf[1] = uint8(h.State)
	binary.BigEndian.PutUint16(buf[2:4], h.GroupID)
	buf[4] = h.TTL
	buf[5] = h.IPVersion
	// buf[6:8] reserved, already zero.
	binary.BigEndian.PutUint64(buf[8:16], h.SenderID)

	buf = appendGroupStateTLV(buf, &msg.GroupState)
	if msg.Auth != nil {
		buf = appendUint8(buf, msg.Auth.tlvType())
		buf = appendUint8(buf, uint8(authValueLength(msg.Auth)))
		buf = msg.Auth.appendValue(buf)
	}
	return buf, nil
}

// Unmarshal decodes an HSRP v2 message from wire bytes. Every slice access is
// bounds checked: a fragment of any length yields a sentinel error instead of
// a panic. The input is copied into value types and is never retained.
func Unmarshal(wire []byte) (*Message, error) {
	if len(wire) < HeaderLength {
		return nil, ErrShortMessage
	}

	if wire[0]>>4 != Version2 {
		return nil, ErrVersion
	}
	opcode := Opcode(wire[0] & 0x0f)
	if !validOpcode(opcode) {
		return nil, ErrUnknownOpcode
	}
	state := State(wire[1])
	if !validState(state) {
		return nil, ErrUnknownState
	}
	groupID := binary.BigEndian.Uint16(wire[2:4])
	if groupID > maxGroupID {
		return nil, ErrInvalidGroup
	}
	ipVersion := wire[5]
	if ipVersion != IPv4 && ipVersion != IPv6 {
		return nil, ErrIPVersion
	}
	if wire[6] != 0 || wire[7] != 0 {
		return nil, ErrReservedField
	}

	msg := &Message{
		Header: Header{
			Opcode:    opcode,
			State:     state,
			GroupID:   groupID,
			TTL:       wire[4],
			IPVersion: ipVersion,
			SenderID:  binary.BigEndian.Uint64(wire[8:16]),
		},
	}

	rest := wire[HeaderLength:]
	var haveGroupState, haveTextAuth, haveMD5Auth bool

	for len(rest) > 0 {
		if len(rest) < tlvHeaderLength {
			return nil, ErrTLVTruncated
		}
		tlvType := rest[0]
		tlvLength := int(rest[1])
		if tlvLength == 0 {
			return nil, ErrZeroTLVLength
		}
		if len(rest) < tlvHeaderLength+tlvLength {
			return nil, ErrTLVTruncated
		}
		value := rest[tlvHeaderLength : tlvHeaderLength+tlvLength]

		switch tlvType {
		case GroupStateTLVType:
			if haveGroupState {
				return nil, ErrDuplicateTLV
			}
			if tlvLength != GroupStateTLVLength {
				return nil, ErrGroupStateLength
			}
			gs := &msg.GroupState
			copy(gs.ActiveIP[:], value[0:16])
			copy(gs.StandbyIP[:], value[16:32])
			gs.HelloTime = binary.BigEndian.Uint32(value[32:36])
			gs.HoldTime = binary.BigEndian.Uint32(value[36:40])
			haveGroupState = true

		case TextAuthTLVType:
			if haveTextAuth {
				return nil, ErrDuplicateTLV
			}
			if tlvLength != TextAuthTLVLength {
				return nil, ErrTextAuthLength
			}
			if haveMD5Auth {
				return nil, ErrConflictingAuth
			}
			textTLV := &TextAuthTLV{}
			copy(textTLV.RawPassword[:], value)
			msg.Auth = textTLV
			haveTextAuth = true

		case MD5AuthTLVType:
			if haveMD5Auth {
				return nil, ErrDuplicateTLV
			}
			if tlvLength != MD5AuthTLVLength {
				return nil, ErrMD5AuthLength
			}
			if haveTextAuth {
				return nil, ErrConflictingAuth
			}
			md5TLV := &MD5AuthTLV{}
			md5TLV.Flags = binary.BigEndian.Uint16(value[0:2])
			md5TLV.Sequence = binary.BigEndian.Uint32(value[2:6])
			copy(md5TLV.Digest[:], value[6:22])
			for _, b := range value[22:26] {
				if b != 0 {
					return nil, ErrMD5Padding
				}
			}
			msg.Auth = md5TLV
			haveMD5Auth = true

		default:
			return nil, ErrUnknownTLVType
		}

		rest = rest[tlvHeaderLength+tlvLength:]
	}

	if !haveGroupState {
		return nil, ErrMissingGroupState
	}
	if err := msg.validate(); err != nil {
		return nil, err
	}
	return msg, nil
}

func (m *Message) validate() error {
	if !validOpcode(m.Header.Opcode) {
		return ErrUnknownOpcode
	}
	if !validState(m.Header.State) {
		return ErrUnknownState
	}
	if m.Header.GroupID > maxGroupID {
		return ErrInvalidGroup
	}
	switch m.Header.IPVersion {
	case IPv4, IPv6:
	default:
		return ErrIPVersion
	}

	if m.GroupState.HelloTime == 0 || m.GroupState.HoldTime == 0 {
		return ErrZeroTimer
	}
	if m.GroupState.HoldTime <= m.GroupState.HelloTime {
		return ErrTimerOrder
	}

	if err := validateAddressFamily(m.Header.IPVersion, m.GroupState.ActiveIP); err != nil {
		return err
	}
	if err := validateAddressFamily(m.Header.IPVersion, m.GroupState.StandbyIP); err != nil {
		return err
	}

	if m.Auth != nil {
		switch auth := m.Auth.(type) {
		case *TextAuthTLV:
			if auth == nil {
				return ErrNilAuth
			}
		case *MD5AuthTLV:
			if auth == nil {
				return ErrNilAuth
			}
		default:
			return ErrUnknownTLVType
		}
	}
	return nil
}

func validateAddressFamily(ipVersion uint8, addr [16]byte) error {
	isV4Mapped := addr[0] == 0 && addr[1] == 0 && addr[2] == 0 && addr[3] == 0 &&
		addr[4] == 0 && addr[5] == 0 && addr[6] == 0 && addr[7] == 0 &&
		addr[8] == 0 && addr[9] == 0 && addr[10] == 0xff && addr[11] == 0xff
	allZero := isAllZero(addr[:])

	switch ipVersion {
	case IPv4:
		if !isV4Mapped && !allZero {
			return ErrAddressFamily
		}
	case IPv6:
		if isV4Mapped {
			return ErrAddressFamily
		}
	}
	return nil
}

func isAllZero(b []byte) bool {
	for _, v := range b {
		if v != 0 {
			return false
		}
	}
	return true
}

func validOpcode(op Opcode) bool {
	switch op {
	case OpHello, OpCoup, OpResign:
		return true
	}
	return false
}

func validState(s State) bool {
	switch s {
	case StateInitial, StateLearn, StateListen, StateSpeak, StateStandby, StateActive:
		return true
	}
	return false
}

func appendGroupStateTLV(buf []byte, gs *GroupStateTLV) []byte {
	buf = appendUint8(buf, GroupStateTLVType)
	buf = appendUint8(buf, GroupStateTLVLength)
	buf = append(buf, gs.ActiveIP[:]...)
	buf = append(buf, gs.StandbyIP[:]...)
	buf = appendUint32(buf, gs.HelloTime)
	buf = appendUint32(buf, gs.HoldTime)
	return buf
}

func authValueLength(auth AuthTLV) int {
	switch auth.tlvType() {
	case TextAuthTLVType:
		return TextAuthTLVLength
	case MD5AuthTLVType:
		return MD5AuthTLVLength
	}
	return 0
}

func maxAuthValueLength(auth AuthTLV) int {
	if auth == nil {
		return 0
	}
	return authValueLength(auth)
}

func appendUint8(buf []byte, v uint8) []byte {
	return append(buf, v)
}

func appendUint16(buf []byte, v uint16) []byte {
	return binary.BigEndian.AppendUint16(buf, v)
}

func appendUint32(buf []byte, v uint32) []byte {
	return binary.BigEndian.AppendUint32(buf, v)
}
