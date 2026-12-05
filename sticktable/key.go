package sticktable

import (
	"fmt"
	"net/netip"
)

// KeyKind classifies a stick-table key, mirroring HAProxy key types.
type KeyKind uint8

// Supported key kinds.
const (
	KindString KeyKind = iota
	KindIPv4
	KindIPv6
)

// Key is a canonical stick-table key. Its String form is the stable
// on-wire and in-map representation.
type Key struct {
	kind  KeyKind
	canon string
}

// StringKey stores an opaque string key.
func StringKey(s string) Key {
	return Key{kind: KindString, canon: s}
}

// IPKey stores an IPv4 or IPv6 address; its kind is derived automatically.
func IPKey(addr netip.Addr) Key {
	if addr.Is6() {
		return Key{kind: KindIPv6, canon: addr.String()}
	}
	return Key{kind: KindIPv4, canon: addr.String()}
}

// ParseKey parses a textual key. Strings that parse as IP addresses become
// IPv4/IPv6 keys; everything else is treated as a string key.
func ParseKey(s string) (Key, error) {
	if s == "" {
		return Key{}, fmt.Errorf("sticktable: empty key")
	}
	if addr, err := netip.ParseAddr(s); err == nil {
		return IPKey(addr), nil
	}
	return StringKey(s), nil
}

// Kind reports the key's classification.
func (k Key) Kind() KeyKind { return k.kind }

// String reports the canonical key text.
func (k Key) String() string { return k.canon }

// Valid reports whether the key was constructed through a public constructor.
func (k Key) Valid() bool { return k.canon != "" }

// Addr returns the IP address for IPv4/IPv6 keys.
func (k Key) Addr() (netip.Addr, bool) {
	if k.kind != KindIPv4 && k.kind != KindIPv6 {
		return netip.Addr{}, false
	}
	addr, err := netip.ParseAddr(k.canon)
	if err != nil {
		return netip.Addr{}, false
	}
	return addr, true
}

// IsIP reports whether the key is an IPv4 or IPv6 address.
func (k Key) IsIP() bool { return k.kind == KindIPv4 || k.kind == KindIPv6 }
