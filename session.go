package openvpnframe

import "encoding/hex"

// Wire field sizes.
const (
	// SessionIDSize is the 64-bit control-channel session identifier carried
	// by both the local and remote session ID fields.
	SessionIDSize = 8
	// PeerSessionIDSize is the 32-bit peer session identifier used by
	// P_DATA_V2 data frames.
	PeerSessionIDSize = 4
)

// SessionID is the 8-byte OpenVPN control-channel session identifier.
type SessionID [SessionIDSize]byte

// String renders the identifier as lowercase hexadecimal.
func (s SessionID) String() string { return hex.EncodeToString(s[:]) }

// Bytes returns the raw identifier bytes. The returned slice aliases the
// array and must not be modified.
func (s SessionID) Bytes() []byte { return s[:] }

// IsZero reports whether every byte is zero. A zero remote session ID is a
// valid value for an initial client hard reset; it must not be confused with
// a missing (truncated) remote session field.
func (s SessionID) IsZero() bool {
	for _, b := range s {
		if b != 0 {
			return false
		}
	}
	return true
}

// Equal reports whether two session identifiers are identical.
func (s SessionID) Equal(other SessionID) bool { return s == other }

// PeerSessionID is the 4-byte P_DATA_V2 peer session identifier.
type PeerSessionID [PeerSessionIDSize]byte

// String renders the identifier as lowercase hexadecimal.
func (p PeerSessionID) String() string { return hex.EncodeToString(p[:]) }

// Bytes returns the raw identifier bytes.
func (p PeerSessionID) Bytes() []byte { return p[:] }

// IsZero reports whether every byte is zero.
func (p PeerSessionID) IsZero() bool {
	for _, b := range p {
		if b != 0 {
			return false
		}
	}
	return true
}
