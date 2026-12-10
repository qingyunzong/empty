package bgp

import (
	"fmt"
	"net/netip"
)

// Prefix is an IPv4 or IPv6 NLRI entry. Addr holds Size significant
// bytes (4 or 16); bits beyond Bits are zeroed during decoding so the
// representation is canonical.
type Prefix struct {
	Bits uint8
	Size uint8 // 4 or 16
	Addr [16]byte
}

// IPv4Prefix builds an IPv4 prefix from a dotted-quad address.
func IPv4Prefix(bits uint8, a, b, c, d byte) Prefix {
	p := Prefix{Bits: bits, Size: 4}
	p.Addr[0], p.Addr[1], p.Addr[2], p.Addr[3] = a, b, c, d
	return p
}

func (p Prefix) String() string {
	if p.Size == 4 {
		return fmt.Sprintf("%s/%d", netip.AddrFrom4([4]byte(p.Addr[:4])), p.Bits)
	}
	return fmt.Sprintf("%s/%d", netip.AddrFrom16(p.Addr), p.Bits)
}

// maxPrefixBits maps an AFI to its address bit length; unknown AFIs are
// bounded by the 16-byte storage of Prefix.
func maxPrefixBits(afi uint16) uint8 {
	switch afi {
	case 1: // IPv4
		return 32
	default: // IPv6 and others
		return 128
	}
}

func addrSize(maxBits uint8) uint8 {
	if maxBits <= 32 {
		return 4
	}
	return 16
}

// decodePrefix reads one <bits, bytes> prefix from c, rejecting bit
// lengths above maxBits and truncated encodings.
func decodePrefix(c *cursor, maxBits uint8) (Prefix, error) {
	var p Prefix
	bits := c.u8()
	if c.err != nil {
		return p, c.err
	}
	if bits > maxBits {
		return p, fmt.Errorf("%w: %d exceeds %d", ErrPrefixLen, bits, maxBits)
	}
	n := int(bits+7) / 8
	raw := c.take(n)
	if c.err != nil {
		return p, fmt.Errorf("%w: prefix /%d needs %d bytes", ErrTruncated, bits, n)
	}
	p.Bits = bits
	p.Size = addrSize(maxBits)
	copy(p.Addr[:], raw)
	if rem := bits % 8; rem != 0 {
		p.Addr[n-1] &= 0xff << (8 - rem) // canonicalize padding bits
	}
	return p, nil
}

// decodePrefixes reads prefixes until c is exhausted.
func decodePrefixes(c *cursor, maxBits uint8) ([]Prefix, error) {
	var out []Prefix
	for !c.empty() {
		p, err := decodePrefix(c, maxBits)
		if err != nil {
			return nil, err
		}
		out = append(out, p)
	}
	return out, c.err
}

// appendPrefix encodes p in <bits, bytes> form.
func appendPrefix(dst []byte, p Prefix) ([]byte, error) {
	maxBits := uint8(32)
	if p.Size > 4 {
		maxBits = 128
	}
	if p.Bits > maxBits {
		return nil, fmt.Errorf("%w: %d exceeds %d", ErrPrefixLen, p.Bits, maxBits)
	}
	n := int(p.Bits+7) / 8
	dst = append(dst, p.Bits)
	return append(dst, p.Addr[:n]...), nil
}

func appendPrefixes(dst []byte, ps []Prefix) ([]byte, error) {
	var err error
	for _, p := range ps {
		if dst, err = appendPrefix(dst, p); err != nil {
			return nil, err
		}
	}
	return dst, nil
}
