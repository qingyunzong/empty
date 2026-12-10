package twamp

import "strconv"

// Mode is the 32-bit TWAMP mode bitmap carried by Server Greeting and
// Client Response messages.
type Mode uint32

// ValidGreeting reports whether m is a legal Server Greeting capability
// bitmap for the RFC 5357 core modes: at least one core bit set and no
// reserved/extension bit set.  A greeting may advertise any non-empty subset
// of unauthenticated, authenticated and encrypted modes.
func (m Mode) ValidGreeting() bool {
	return m != 0 && m&^ModeCoreMask == 0
}

// ValidSelection reports whether m is the exactly-one-mode selection that a
// Client Response must carry: precisely one of ModeUnauthenticated,
// ModeAuthenticated or ModeEncrypted.
func (m Mode) ValidSelection() bool {
	switch m {
	case ModeUnauthenticated, ModeAuthenticated, ModeEncrypted:
		return true
	default:
		return false
	}
}

// Has reports whether m contains all bits in other.
func (m Mode) Has(other Mode) bool { return m&other == other }

// String renders the bitmap using the canonical mode names, e.g.
// "authenticated|encrypted" or "0x00000009".
func (m Mode) String() string {
	if m == 0 {
		return "none"
	}
	names := make([]byte, 0, 32)
	sep := ""
	if m.Has(ModeUnauthenticated) {
		names = append(names, "unauthenticated"...)
		sep = "|"
	}
	if m.Has(ModeAuthenticated) {
		names = append(names, sep...)
		names = append(names, "authenticated"...)
		sep = "|"
	}
	if m.Has(ModeEncrypted) {
		names = append(names, sep...)
		names = append(names, "encrypted"...)
	}
	if m&^ModeCoreMask != 0 {
		names = append(names, sep...)
		names = append(names, "reserved:0x"...)
		names = strconv.AppendUint(names, uint64(m&^ModeCoreMask), 16)
	}
	if m&ModeCoreMask == 0 {
		return "0x" + strconv.FormatUint(uint64(m), 16)
	}
	return string(names)
}

// AcceptCode is the one-octet accept/status code in Server-Start and
// Accept-Session messages.
type AcceptCode uint8

// Valid reports whether c is one of the RFC 4656 §3.3 defined codes
// (0..5).  Codes above 5 are reserved and rejected by the strict decoder.
func (c AcceptCode) Valid() bool { return c <= AcceptKnownMax }

// OK reports whether the code is AcceptOK (0).
func (c AcceptCode) OK() bool { return c == AcceptOK }

// String returns the canonical meaning of the code.
func (c AcceptCode) String() string {
	switch c {
	case AcceptOK:
		return "OK"
	case AcceptFailure:
		return "Failure"
	case AcceptInternalError:
		return "InternalError"
	case AcceptNotSupported:
		return "NotSupported"
	case AcceptPermanentResourceLimitation:
		return "PermanentResourceLimitation"
	case AcceptTemporaryResourceLimitation:
		return "TemporaryResourceLimitation"
	default:
		return "Reserved(" + strconv.Itoa(int(c)) + ")"
	}
}
