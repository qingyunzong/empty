package prefixrt

import (
	"errors"
	"net/netip"
	"time"
)

// Family selects the IPv4 or IPv6 routing table.
type Family uint8

const (
	// V4 is the IPv4 table (32-bit prefixes).
	V4 Family = 4
	// V6 is the IPv6 table (128-bit prefixes).
	V6 Family = 6
)

func (f Family) maxBits() int {
	if f == V4 {
		return 32
	}
	return 128
}

// Prefix is a validated, normalized CIDR prefix bound to one family.
type Prefix struct {
	addr   Addr
	bits   int
	family Family
}

// ParsePrefix parses an "ip/bits" CIDR such as "10.0.0.0/8" or
// "2001:db8::/32". The host bits are masked so equal prefixes compare equal.
func ParsePrefix(s string) (Prefix, error) {
	p, err := netip.ParsePrefix(s)
	if err != nil {
		return Prefix{}, err
	}
	return prefixFromNetip(p.Masked()), nil
}

// MustParsePrefix parses a prefix or panics; it is intended for constants and
// tests.
func MustParsePrefix(s string) Prefix {
	p, err := ParsePrefix(s)
	if err != nil {
		panic(err)
	}
	return p
}

func prefixFromNetip(p netip.Prefix) Prefix {
	var out Prefix
	if p.Addr().Is4() {
		out.family = V4
	} else {
		out.family = V6
	}
	out.bits = p.Bits()
	raw := p.Addr().As16()
	if p.Addr().Is4() {
		// IPv4 occupies the low 4 bytes of Addr; As16 returns the 4-in-6
		// mapping, so shift the meaningful bytes into position.
		copy(out.addr[:4], raw[12:16])
	} else {
		copy(out.addr[:], raw[:])
	}
	// Normalize: zero any host bits beyond the declared length.
	out.addr = truncateKey(out.addr, out.bits)
	return out
}

// Bits returns the prefix length.
func (p Prefix) Bits() int { return p.bits }

// Family returns V4 or V6.
func (p Prefix) Family() Family { return p.family }

// String returns the canonical CIDR text.
func (p Prefix) String() string {
	var addr netip.Addr
	var ok bool
	if p.family == V4 {
		addr, ok = netip.AddrFromSlice(p.addr[:4])
	} else {
		addr, ok = netip.AddrFromSlice(p.addr[:])
	}
	if !ok {
		return ""
	}
	return netip.PrefixFrom(addr, p.bits).String()
}

// Route is a stored routing entry. Instances are treated as immutable once
// passed to the table; the package copies them on every update.
type Route struct {
	Prefix  Prefix
	NextHop string
	Metric  uint32
	// TTL is the optional time-to-live. A zero TTL means the route never
	// expires. Expired routes behave as absent until a sweeper removes them.
	TTL       time.Duration
	ExpiresAt int64
	Tag       uint64
}

func (r *Route) withExpiry(now time.Time) *Route {
	c := *r
	if c.TTL > 0 {
		c.ExpiresAt = now.Add(c.TTL).UnixNano()
	} else {
		c.ExpiresAt = 0
	}
	return &c
}

// OpKind enumerates the operations allowed inside one atomic batch.
type OpKind uint8

const (
	// OpUpsert inserts or replaces a route.
	OpUpsert OpKind = iota + 1
	// OpDelete removes a route for a prefix if present.
	OpDelete
	// OpSwitchHop changes NextHop for every route currently using OldHop.
	OpSwitchHop
)

// Op is a single mutation within a Batch. A batch is applied as one indivisible
// unit: either every operation is visible after a crash or none of them is.
type Op struct {
	Kind   OpKind
	Route  Route
	OldHop string
	NewHop string
}

// Upsert returns an insert-or-replace operation.
func Upsert(r Route) Op { return Op{Kind: OpUpsert, Route: r} }

// Delete returns a removal operation for the given prefix.
func Delete(p Prefix) Op { return Op{Kind: OpDelete, Route: Route{Prefix: p}} }

// SwitchNextHop returns an operation that atomically re-homes every route
// currently pointing at oldHop onto newHop.
func SwitchNextHop(oldHop, newHop string) Op {
	return Op{Kind: OpSwitchHop, OldHop: oldHop, NewHop: newHop}
}

// ErrClosed is returned when a method is called after Close.
var ErrClosed = errors.New("prefixrt: table is closed")

// ErrFamilyMismatch is returned when an IPv6 prefix is used against the IPv4
// table or vice versa.
var ErrFamilyMismatch = errors.New("prefixrt: prefix family does not match table")
