package boundedhash

import (
	"crypto/sha256"
	"encoding/binary"
	"strconv"
)

// hashToken returns a stable 64-bit ring position. FNV-1a is deterministic,
// while SHA-256 provides strong avalanche for sequentially generated keys and
// virtual-node names. Only one key hash is computed per routing decision; ring
// tokens are computed once during topology construction.
func hashToken(value string) uint64 {
	digest := sha256.Sum256([]byte(value))
	return binary.BigEndian.Uint64(digest[:8])
}

func keyToken(key string) uint64 {
	return hashToken("boundedhash/key/" + key)
}

func virtualNodeToken(id NodeID, replica int) uint64 {
	return hashToken("boundedhash/vnode/" + string(id) + "/" + strconv.Itoa(replica))
}
