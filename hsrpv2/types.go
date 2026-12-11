package hsrpv2

import (
	"net/netip"
)

// Header is the fixed sixteen byte HSRP v2 common header.
type Header struct {
	Opcode    Opcode
	State     State
	GroupID   uint16
	TTL       uint8
	IPVersion uint8
	SenderID  uint64
}

// GroupStateTLV is the mandatory, fixed length (40 value bytes) Group State
// TLV. Both router addresses use sixteen byte wire storage: a four byte IPv4
// address is carried as an IPv4-mapped IPv6 address.
type GroupStateTLV struct {
	ActiveIP  [16]byte
	StandbyIP [16]byte
	HelloTime uint32
	HoldTime  uint32
}

// ActiveAddr decodes the active router wire address as a netip.Addr.
func (g *GroupStateTLV) ActiveAddr() netip.Addr {
	addr := netip.AddrFrom16(g.ActiveIP)
	return addr.Unmap()
}

// StandbyAddr decodes the standby router wire address as a netip.Addr.
func (g *GroupStateTLV) StandbyAddr() netip.Addr {
	addr := netip.AddrFrom16(g.StandbyIP)
	return addr.Unmap()
}

// SetActiveAddr stores addr in the sixteen byte active router slot. IPv4
// addresses are stored in IPv4-mapped form so that the IP version identifier
// can be verified against the address family during decode.
func (g *GroupStateTLV) SetActiveAddr(addr netip.Addr) {
	g.ActiveIP = addr.WithZone("").As16()
}

// SetStandbyAddr stores addr in the sixteen byte standby router slot.
func (g *GroupStateTLV) SetStandbyAddr(addr netip.Addr) {
	g.StandbyIP = addr.WithZone("").As16()
}

// AuthTLV is implemented by the two supported authentication TLVs.
type AuthTLV interface {
	tlvType() uint8
	validate() error
	appendValue(buf []byte) []byte
}

// TextAuthTLV carries the eight byte clear text password. Trailing NUL bytes
// are part of the wire value and are preserved; Password returns the trimmed
// form while RawPassword exposes the exact eight bytes.
type TextAuthTLV struct {
	RawPassword [8]byte
}

// NewTextAuthTLV builds a Text Authentication TLV, padding password with NUL
// bytes and rejecting values longer than eight bytes.
func NewTextAuthTLV(password string) (*TextAuthTLV, error) {
	if len(password) > TextAuthTLVLength {
		return nil, ErrTextAuthLength
	}
	tlv := &TextAuthTLV{}
	copy(tlv.RawPassword[:], password)
	return tlv, nil
}

// Password returns the clear text password without trailing NUL padding.
func (t *TextAuthTLV) Password() string {
	end := len(t.RawPassword)
	for end > 0 && t.RawPassword[end-1] == 0 {
		end--
	}
	return string(t.RawPassword[:end])
}

func (t *TextAuthTLV) tlvType() uint8 { return TextAuthTLVType }

func (t *TextAuthTLV) validate() error { return nil }

func (t *TextAuthTLV) appendValue(buf []byte) []byte {
	return append(buf, t.RawPassword[:]...)
}

// MD5AuthTLV carries the twenty six byte MD5 authentication value.
type MD5AuthTLV struct {
	Flags    uint16
	Sequence uint32
	Digest   [16]byte
}

func (m *MD5AuthTLV) tlvType() uint8 { return MD5AuthTLVType }

func (m *MD5AuthTLV) validate() error { return nil }

func (m *MD5AuthTLV) appendValue(buf []byte) []byte {
	buf = appendUint16(buf, m.Flags)
	buf = appendUint32(buf, m.Sequence)
	buf = append(buf, m.Digest[:]...)
	return append(buf, 0, 0, 0, 0)
}

// Message is a decoded HSRP v2 control message.
type Message struct {
	Header     Header
	GroupState GroupStateTLV
	Auth       AuthTLV
}
