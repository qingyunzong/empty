package blocksync

import (
	"crypto/rand"
	"crypto/sha256"
	"math/bits"
)

// DefaultStrongHashLen is the default number of retained SHA-256 bytes per
// block (128-bit strong hashes).
const DefaultStrongHashLen = 16

// DefaultSaltLen is the default random per-signature salt length.
const DefaultSaltLen = 8

const (
	minBlockSize = 1 << 9  // 512 bytes
	maxBlockSize = 1 << 20 // 1 MiB
)

// ChooseBlockSize picks a power-of-two block size that keeps the per-block
// signature table small even for multi-GB files while keeping individual
// blocks reasonably large. It targets roughly sqrt(fileSize) bytes per block
// and clamps the result to [512B, 1MiB]. A non-positive size yields the
// minimum block size.
func ChooseBlockSize(fileSize int64) int {
	if fileSize <= 0 {
		return minBlockSize
	}
	// ceil(log2(sqrt(fileSize))) = ceil(0.5 * log2(fileSize)).
	k := (bits.Len64(uint64(fileSize)-1) + 1) / 2
	size := 1 << k
	if size < minBlockSize {
		return minBlockSize
	}
	if size > maxBlockSize {
		return maxBlockSize
	}
	return size
}

// StrongHash computes the salted truncated SHA-256 of data. The salt is mixed
// in via h.Write(salt || data), so an attacker cannot precompute collisions
// against a fixed block hash; only the first strongLen digest bytes are
// retained.
func StrongHash(salt []byte, data []byte, strongLen int) []byte {
	h := sha256.New()
	if len(salt) > 0 {
		h.Write(salt)
	}
	h.Write(data)
	return h.Sum(nil)[:strongLen]
}

// newSalt returns n cryptographically random bytes.
func newSalt(n int) ([]byte, error) {
	salt := make([]byte, n)
	if _, err := rand.Read(salt); err != nil {
		return nil, err
	}
	return salt, nil
}
