package hsrpv2

import (
	"encoding/binary"
	"fmt"
	"net/netip"
)

const (
	// headerLen is the length of the fixed packet header, excluding the
	// virtual IP address.
	headerLen = 15
	// lengthPrefixLen is the length of the stream encapsulation prefix.
	lengthPrefixLen = 2
	// maxPacketLen is the largest packet encodable in the stream
	// encapsulation (the length prefix is a uint16).
	maxPacketLen = 0xFFFF
)

// MinPacketLen is the smallest valid packet length: the fixed header plus
// an IPv4 virtual address, with no TLVs.
const MinPacketLen = headerLen + 4

func validOpcode(op uint8) bool { return op <= OpcodeResign }

func validState(s uint8) bool {
	switch s {
	case StateInitial, StateLearn, StateListen, StateSpeak, StateStandby, StateActive:
		return true
	}
	return false
}

func validIPVersion(v uint8) bool { return v == IPVersion4 || v == IPVersion6 }

// addrLen returns the virtual IP address length for an IP version. The
// caller must have validated the version with validIPVersion.
func addrLen(ipVersion uint8) int {
	if ipVersion == IPVersion6 {
		return 16
	}
	return 4
}

func (gs GroupState) validate() error {
	if gs.Version != Version {
		return fmt.Errorf("%w: group state TLV has version %d", ErrInvalidVersion, gs.Version)
	}
	if !validOpcode(gs.Opcode) {
		return fmt.Errorf("%w: group state TLV has opcode %d", ErrInvalidOpcode, gs.Opcode)
	}
	if !validIPVersion(gs.IPVersion) {
		return fmt.Errorf("%w: group state TLV has IP version %d", ErrInvalidIPVersion, gs.IPVersion)
	}
	if !validState(gs.State) {
		return fmt.Errorf("%w: group state TLV has state %d", ErrInvalidState, gs.State)
	}
	return nil
}

func (t *TLV) validate() error {
	if !t.Type.valid() {
		return fmt.Errorf("%w: %d", ErrUnknownTLVType, byte(t.Type))
	}
	switch v := t.Value.(type) {
	case GroupState:
		if t.Type != TLVGroupState {
			return fmt.Errorf("%w: group state value carried by TLV type %d", ErrTLVLength, byte(t.Type))
		}
		return v.validate()
	case InterfaceState:
		if t.Type != TLVInterfaceState {
			return fmt.Errorf("%w: interface state value carried by TLV type %d", ErrTLVLength, byte(t.Type))
		}
	case TextAuth:
		if t.Type != TLVTextAuth {
			return fmt.Errorf("%w: text auth value carried by TLV type %d", ErrTLVLength, byte(t.Type))
		}
	case MD5Auth:
		if t.Type != TLVMD5Auth {
			return fmt.Errorf("%w: MD5 auth value carried by TLV type %d", ErrTLVLength, byte(t.Type))
		}
	default:
		return fmt.Errorf("%w: TLV type %d carries unexpected value %T", ErrTLVLength, byte(t.Type), t.Value)
	}
	return nil
}

// Validate checks the frame header fields and all TLVs. It returns nil if
// the frame can be encoded.
func (f *Frame) Validate() error {
	if f.Version != Version {
		return fmt.Errorf("%w: got %d", ErrInvalidVersion, f.Version)
	}
	if !validOpcode(f.Opcode) {
		return fmt.Errorf("%w: got %d", ErrInvalidOpcode, f.Opcode)
	}
	if !validState(f.State) {
		return fmt.Errorf("%w: got %d", ErrInvalidState, f.State)
	}
	if !validIPVersion(f.IPVersion) {
		return fmt.Errorf("%w: got %d", ErrInvalidIPVersion, f.IPVersion)
	}
	if f.Group > MaxGroup {
		return fmt.Errorf("%w: got %d", ErrGroupRange, f.Group)
	}
	if err := f.checkVirtualIP(); err != nil {
		return err
	}
	for i := range f.TLVs {
		if err := f.TLVs[i].validate(); err != nil {
			return err
		}
	}
	return nil
}

func (f *Frame) checkVirtualIP() error {
	if f.IPVersion == IPVersion4 {
		if !f.VirtualIP.Is4() {
			return fmt.Errorf("%w: %s is not an IPv4 address", ErrVirtualIP, f.VirtualIP)
		}
		return nil
	}
	if !f.VirtualIP.Is6() || f.VirtualIP.Is4In6() {
		return fmt.Errorf("%w: %s is not an IPv6 address", ErrVirtualIP, f.VirtualIP)
	}
	return nil
}

// packetLen returns the encoded packet length of a validated frame.
func (f *Frame) packetLen() int {
	n := headerLen + addrLen(f.IPVersion)
	for i := range f.TLVs {
		n += 2 + f.TLVs[i].Type.valueLen()
	}
	return n
}

// MarshalBinary implements encoding.BinaryMarshaler. It is equivalent to
// Marshal.
func (f *Frame) MarshalBinary() ([]byte, error) {
	return Marshal(f)
}

// Marshal validates f and encodes it into a single HSRP v2 packet (without
// the stream length prefix).
func Marshal(f *Frame) ([]byte, error) {
	if err := f.Validate(); err != nil {
		return nil, err
	}
	n := f.packetLen()
	if n > maxPacketLen {
		return nil, fmt.Errorf("%w: %d bytes", ErrPacketTooLarge, n)
	}
	b := make([]byte, 0, n)
	b = append(b, f.Version, f.Opcode, f.State, f.IPVersion)
	b = binary.BigEndian.AppendUint16(b, f.Group)
	b = append(b, f.Identifier[:]...)
	b = append(b, f.Priority, f.Hellotime, f.Holdtime)
	if f.IPVersion == IPVersion4 {
		a4 := f.VirtualIP.As4()
		b = append(b, a4[:]...)
	} else {
		a16 := f.VirtualIP.As16()
		b = append(b, a16[:]...)
	}
	for i := range f.TLVs {
		t := &f.TLVs[i]
		b = append(b, byte(t.Type), byte(t.Type.valueLen()))
		b = appendTLVValue(b, t)
	}
	return b, nil
}

// appendTLVValue appends the encoded value of a validated TLV.
func appendTLVValue(b []byte, t *TLV) []byte {
	switch v := t.Value.(type) {
	case GroupState:
		return append(b, v.Version, v.Opcode, v.IPVersion, v.State)
	case InterfaceState:
		b = binary.BigEndian.AppendUint16(b, v.ActiveGroups)
		return binary.BigEndian.AppendUint16(b, v.PassiveGroups)
	case TextAuth:
		return append(b, v.Key[:]...)
	case MD5Auth:
		b = binary.BigEndian.AppendUint16(b, v.KeyID)
		return append(b, v.Digest[:]...)
	}
	panic("hsrpv2: unvalidated TLV")
}

// Decode parses a single HSRP v2 packet (without the stream length
// prefix). The input must contain exactly one packet; trailing bytes are
// rejected. It returns a validation error wrapping one of the package
// sentinels for malformed input and never panics.
func Decode(b []byte) (*Frame, error) {
	if len(b) < headerLen {
		return nil, fmt.Errorf("%w: header needs %d bytes, got %d", ErrTruncated, headerLen, len(b))
	}
	f := &Frame{
		Version:   b[0],
		Opcode:    b[1],
		State:     b[2],
		IPVersion: b[3],
		Group:     binary.BigEndian.Uint16(b[4:6]),
		Priority:  b[12],
		Hellotime: b[13],
		Holdtime:  b[14],
	}
	copy(f.Identifier[:], b[6:12])
	if f.Version != Version {
		return nil, fmt.Errorf("%w: got %d", ErrInvalidVersion, f.Version)
	}
	if !validOpcode(f.Opcode) {
		return nil, fmt.Errorf("%w: got %d", ErrInvalidOpcode, f.Opcode)
	}
	if !validState(f.State) {
		return nil, fmt.Errorf("%w: got %d", ErrInvalidState, f.State)
	}
	if !validIPVersion(f.IPVersion) {
		return nil, fmt.Errorf("%w: got %d", ErrInvalidIPVersion, f.IPVersion)
	}
	if f.Group > MaxGroup {
		return nil, fmt.Errorf("%w: got %d", ErrGroupRange, f.Group)
	}
	al := addrLen(f.IPVersion)
	if len(b) < headerLen+al {
		return nil, fmt.Errorf("%w: virtual IP needs %d bytes, got %d", ErrTruncated, headerLen+al, len(b))
	}
	if f.IPVersion == IPVersion4 {
		f.VirtualIP = netip.AddrFrom4([4]byte(b[headerLen : headerLen+4]))
	} else {
		f.VirtualIP = netip.AddrFrom16([16]byte(b[headerLen : headerLen+16]))
	}
	off := headerLen + al
	for off < len(b) {
		if len(b)-off < 2 {
			return nil, fmt.Errorf("%w: TLV header at offset %d needs 2 bytes, got %d", ErrTruncated, off, len(b)-off)
		}
		typ := TLVType(b[off])
		l := int(b[off+1])
		if len(b)-off-2 < l {
			return nil, fmt.Errorf("%w: TLV type %d at offset %d declares %d bytes, only %d left in packet",
				ErrTLVLength, b[off], off, l, len(b)-off-2)
		}
		tlv, err := decodeTLV(typ, b[off+2:off+2+l])
		if err != nil {
			return nil, err
		}
		f.TLVs = append(f.TLVs, tlv)
		off += 2 + l
	}
	return f, nil
}

// decodeTLV parses and validates one TLV value. val must be exactly the
// declared value bytes.
func decodeTLV(typ TLVType, val []byte) (TLV, error) {
	if !typ.valid() {
		return TLV{}, fmt.Errorf("%w: %d", ErrUnknownTLVType, byte(typ))
	}
	if want := typ.valueLen(); len(val) != want {
		return TLV{}, fmt.Errorf("%w: TLV type %d needs %d value bytes, got %d", ErrTLVLength, byte(typ), want, len(val))
	}
	switch typ {
	case TLVGroupState:
		gs := GroupState{Version: val[0], Opcode: val[1], IPVersion: val[2], State: val[3]}
		if err := gs.validate(); err != nil {
			return TLV{}, err
		}
		return TLV{Type: typ, Value: gs}, nil
	case TLVInterfaceState:
		return TLV{Type: typ, Value: InterfaceState{
			ActiveGroups:  binary.BigEndian.Uint16(val[0:2]),
			PassiveGroups: binary.BigEndian.Uint16(val[2:4]),
		}}, nil
	case TLVTextAuth:
		return TLV{Type: typ, Value: TextAuth{Key: [8]byte(val)}}, nil
	default: // TLVMD5Auth
		return TLV{Type: typ, Value: MD5Auth{
			KeyID:  binary.BigEndian.Uint16(val[0:2]),
			Digest: [16]byte(val[2:18]),
		}}, nil
	}
}
