package turn

import (
	"crypto/rand"
	"encoding/hex"
	"time"
)

type nonceEntry struct {
	value    string
	realm    string
	expireAt time.Time
}

// NonceManager issues opaque nonces and rotates them when they age out.
type NonceManager struct {
	realm    string
	lifetime time.Duration
	entries  map[string]*nonceEntry
}

func newNonceManager(realm string, lifetime time.Duration) *NonceManager {
	return &NonceManager{
		realm:    realm,
		lifetime: lifetime,
		entries:  make(map[string]*nonceEntry),
	}
}

// Issue mints a fresh nonce bound to the server realm.
func (n *NonceManager) Issue(now time.Time) (string, error) {
	raw := make([]byte, 16)
	if _, err := rand.Read(raw); err != nil {
		return "", err
	}
	value := hex.EncodeToString(raw)
	n.entries[value] = &nonceEntry{
		value:    value,
		realm:    n.realm,
		expireAt: now.Add(n.lifetime),
	}
	return value, nil
}

// validate returns true only while the nonce exists and has not expired.
func (n *NonceManager) validate(value string, now time.Time) bool {
	entry, ok := n.entries[value]
	if !ok {
		return false
	}
	if !now.Before(entry.expireAt) {
		delete(n.entries, value)
		return false
	}
	return true
}

func (n *NonceManager) sweep(now time.Time) {
	for value, entry := range n.entries {
		if !now.Before(entry.expireAt) {
			delete(n.entries, value)
		}
	}
}
