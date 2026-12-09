package backupguard

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
)

// Hash is a SHA-256 segment or checkpoint anchor.
type Hash [sha256.Size]byte

// String returns the lowercase hexadecimal representation of the hash.
func (h Hash) String() string {
	return hex.EncodeToString(h[:])
}

// IsZero reports whether the hash is the all-zero genesis anchor.
func (h Hash) IsZero() bool {
	return h == Hash{}
}

// MarshalText implements encoding.TextMarshaler.
func (h Hash) MarshalText() ([]byte, error) {
	return []byte(h.String()), nil
}

// UnmarshalText implements encoding.TextUnmarshaler.
func (h *Hash) UnmarshalText(text []byte) error {
	if len(text) == 0 {
		*h = Hash{}
		return nil
	}
	decoded, err := hex.DecodeString(string(text))
	if err != nil || len(decoded) != sha256.Size {
		return fmt.Errorf("%w: expected %d hex bytes", ErrInvalidCheckpoint, sha256.Size)
	}
	copy(h[:], decoded)
	return nil
}

// SegmentHash computes the committed hash of an immutable segment. The framing
// is canonical and includes the sequence, previous anchor, payload length and
// payload, so sequence reassignment or payload tampering changes the hash.
func SegmentHash(seq uint64, previous Hash, payload []byte) Hash {
	hasher := sha256.New()
	var fixed [8]byte

	binary.BigEndian.PutUint64(fixed[:], seq)
	_, _ = hasher.Write(fixed[:])
	_, _ = hasher.Write(previous[:])

	binary.BigEndian.PutUint64(fixed[:], uint64(len(payload)))
	_, _ = hasher.Write(fixed[:])
	_, _ = hasher.Write(payload)

	var sum Hash
	copy(sum[:], hasher.Sum(nil))
	return sum
}
