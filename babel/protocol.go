package babel

import (
	"fmt"
	"net/netip"
	"time"
)

const (
	// Magic and Version are the values in every Babel packet header.
	Magic   uint8 = 42
	Version uint8 = 2

	// Infinity is the Babel metric value meaning unreachable.
	Infinity uint16 = 0xffff

	// HeaderSize is the fixed size of a Babel packet header.
	HeaderSize = 4

	// MaxPacketBody is imposed by the 16-bit body length field.
	MaxPacketBody = 0xffff
)

// TLV type values assigned by RFC 8966.
const (
	TypePad1         uint8 = 0
	TypePadN         uint8 = 1
	TypeAckRequest   uint8 = 2
	TypeAck          uint8 = 3
	TypeHello        uint8 = 4
	TypeIHU          uint8 = 5
	TypeRouterID     uint8 = 6
	TypeNextHop      uint8 = 7
	TypeUpdate       uint8 = 8
	TypeRouteRequest uint8 = 9
	TypeSeqNoRequest uint8 = 10
)

// AddressEncodings assigned by RFC 8966 and RFC 9229.
type AddressEncoding uint8

const (
	AEWildcard      AddressEncoding = 0
	AEIPv4          AddressEncoding = 1
	AEIPv6          AddressEncoding = 2
	AELinkLocalIPv6 AddressEncoding = 3
	AEIPv4ViaIPv6   AddressEncoding = 4
)

// AddressFamily returns the IP family represented by ae, or an empty string
// for unsupported encodings.
func (ae AddressEncoding) AddressFamily() string {
	switch ae {
	case AEIPv4, AEIPv4ViaIPv6:
		return "ipv4"
	case AEIPv6, AELinkLocalIPv6:
		return "ipv6"
	default:
		return ""
	}
}

// AddrBits returns the number of bits in an address of this encoding.
func (ae AddressEncoding) AddrBits() int {
	switch ae.AddressFamily() {
	case "ipv4":
		return 32
	case "ipv6":
		return 128
	default:
		return 0
	}
}

// WireBytes returns the address width used on the wire by this encoding.
// Link-local IPv6 addresses omit the implied fe80::/64 prefix and occupy only
// their 64-bit interface identifier.
func (ae AddressEncoding) WireBytes() int {
	switch ae {
	case AEIPv4, AEIPv4ViaIPv6:
		return 4
	case AELinkLocalIPv6:
		return 8
	case AEIPv6:
		return 16
	default:
		return 0
	}
}

// RouterID is the 8-octet identifying value of a Babel router.
type RouterID [8]byte

// String formats a router-id as eight hexadecimal octets.
func (id RouterID) String() string {
	return fmt.Sprintf("%02x%02x%02x%02x%02x%02x%02x%02x",
		id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7])
}

// IsZero reports whether the router-id is all zeroes.
func (id RouterID) IsZero() bool {
	return id == RouterID{}
}

// RouterIDFromAddr derives the low-order 8 octets of an IPv6 address.  This is
// the derivation used by the R flag of an Update TLV.
func RouterIDFromAddr(addr netip.Addr) (RouterID, bool) {
	if !addr.Is6() {
		return RouterID{}, false
	}
	b := addr.As16()
	return RouterID([8]byte{b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]}), true
}

// CentisecondsToDuration converts a Babel interval to time.Duration.
func CentisecondsToDuration(cs uint16) time.Duration {
	return time.Duration(cs) * 10 * time.Millisecond
}

// DurationToCentiseconds converts a duration to a 16-bit Babel interval.
func DurationToCentiseconds(d time.Duration) (uint16, error) {
	if d <= 0 {
		return 0, nil
	}
	cs := d / (10 * time.Millisecond)
	if cs > 0xffff {
		return 0, fmt.Errorf("babel: interval %s exceeds 65535 centiseconds", d)
	}
	return uint16(cs), nil
}

// PrefixAddress returns a netip.Prefix for a prefix address and length.  A
// wildcard (ae == 0) is represented by the zero netip.Prefix.
func PrefixAddress(ae AddressEncoding, bytes []byte, plen int) (netip.Prefix, error) {
	if ae == AEWildcard {
		if plen != 0 || len(bytes) != 0 {
			return netip.Prefix{}, fmt.Errorf("babel: wildcard prefix must have zero length")
		}
		return netip.Prefix{}, nil
	}
	bits := ae.AddrBits()
	if bits == 0 {
		return netip.Prefix{}, fmt.Errorf("babel: unsupported address encoding %d", ae)
	}
	if plen < 0 || plen > bits {
		return netip.Prefix{}, fmt.Errorf("babel: prefix length %d out of range for AE %d", plen, ae)
	}
	need := (plen + 7) / 8
	if len(bytes) != need {
		return netip.Prefix{}, fmt.Errorf("babel: prefix needs %d octets, got %d", need, len(bytes))
	}
	var full [16]byte
	wireLen := bits / 8
	copy(full[:], bytes)
	addr := netip.AddrFrom4([4]byte{full[0], full[1], full[2], full[3]})
	if wireLen == 16 {
		addr = netip.AddrFrom16(full)
	}
	prefix := netip.PrefixFrom(addr, plen)
	if !prefix.IsValid() {
		return netip.Prefix{}, fmt.Errorf("babel: invalid prefix")
	}
	return prefix.Masked(), nil
}

// PrefixEncoding returns the RFC 8966 address encoding and wire representation
// for a netip.Prefix.
func PrefixEncoding(prefix netip.Prefix, linkLocal bool) (AddressEncoding, []byte, error) {
	if !prefix.IsValid() {
		return AEWildcard, nil, fmt.Errorf("babel: invalid prefix")
	}
	prefix = prefix.Masked()
	addr := prefix.Addr()
	ae := AEIPv4
	if addr.Is6() {
		ae = AEIPv6
	}
	maxBits := ae.AddrBits()
	if prefix.Bits() < 0 || prefix.Bits() > maxBits {
		return 0, nil, fmt.Errorf("babel: prefix length %d out of range", prefix.Bits())
	}
	need := (prefix.Bits() + 7) / 8
	var full [16]byte
	if addr.Is4() {
		a4 := addr.As4()
		copy(full[:], a4[:])
	} else {
		full = addr.As16()
	}
	return ae, append([]byte(nil), full[:need]...), nil
}

// PrefixBytes returns the minimal prefix representation: ceil(plen/8)
// significant octets.
func PrefixBytes(prefix netip.Prefix) ([]byte, error) {
	ae, bytes, err := PrefixEncoding(prefix, false)
	if err != nil {
		return nil, err
	}
	_ = ae
	return bytes, nil
}

func validatePrefixAE(ae AddressEncoding, prefix netip.Prefix) error {
	if !prefix.IsValid() {
		return fmt.Errorf("babel: invalid prefix")
	}
	if prefix.Bits() > ae.AddrBits() {
		return fmt.Errorf("babel: prefix length %d exceeds AE %d", prefix.Bits(), ae)
	}
	switch ae {
	case AEIPv4, AEIPv4ViaIPv6:
		if !prefix.Addr().Is4() {
			return fmt.Errorf("babel: AE %d requires an IPv4 prefix", ae)
		}
	case AEIPv6, AELinkLocalIPv6:
		if !prefix.Addr().Is6() {
			return fmt.Errorf("babel: AE %d requires an IPv6 prefix", ae)
		}
	}
	return nil
}
