package deletion

import (
	"encoding/binary"
	"math/bits"
)

// wordBits is the number of row ids covered by one 64-bit bitmap word.
const wordBits = 64

// ensureWords grows words to hold wordIndex(row)+1 entries, zero-filling new
// slots. It never shrinks: deletion state is monotone.
func ensureWords(words []uint64, row uint32) []uint64 {
	need := int(row/wordBits) + 1
	if need <= len(words) {
		return words
	}
	grown := make([]uint64, need)
	copy(grown, words)
	return grown
}

// setBit marks a single row deleted and reports whether it changed the bitmap.
func setBit(words []uint64, row uint32) ([]uint64, bool) {
	words = ensureWords(words, row)
	idx := row / wordBits
	mask := uint64(1) << (row % wordBits)
	if words[idx]&mask != 0 {
		return words, false
	}
	words[idx] |= mask
	return words, true
}

// overlayWords ORs a packed bitmap into dst, growing it when needed. The
// caller passes src as native words; encoding/decoding happens at the boundary.
func overlayWords(dst, src []uint64) []uint64 {
	if len(src) > len(dst) {
		grown := make([]uint64, len(src))
		copy(grown, dst)
		dst = grown
	}
	for i, w := range src {
		dst[i] |= w
	}
	return dst
}

// packedWordsForRows builds a packed bitmap covering every row in a sorted,
// deduplicated slice. The returned words are sized to the largest row only.
func packedWordsForRows(sortedRows []uint32) []uint64 {
	if len(sortedRows) == 0 {
		return nil
	}
	words := make([]uint64, int(sortedRows[len(sortedRows)-1]/wordBits)+1)
	for _, row := range sortedRows {
		words[row/wordBits] |= uint64(1) << (row % wordBits)
	}
	return words
}

// countSet returns the number of deleted rows in a packed bitmap.
func countSet(words []uint64) uint64 {
	var n uint64
	for _, w := range words {
		n += uint64(bits.OnesCount64(w))
	}
	return n
}

// encodeWords serializes native words into a little-endian byte stream.
func encodeWords(words []uint64) []byte {
	buf := make([]byte, 8*len(words))
	for i, w := range words {
		binary.LittleEndian.PutUint64(buf[8*i:], w)
	}
	return buf
}

// decodeWords reverses encodeWords and rejects truncated streams.
func decodeWords(payload []byte) ([]uint64, error) {
	if len(payload)%8 != 0 {
		return nil, errCorruptPayload
	}
	words := make([]uint64, len(payload)/8)
	for i := range words {
		words[i] = binary.LittleEndian.Uint64(payload[8*i:])
	}
	return words, nil
}

// sortDedupRows returns a sorted, deduplicated copy of rows. It uses an
// insertion sort for tiny batches and radix sort otherwise so callers never
// pay a generic reflection-heavy sort on hot paths.
func sortDedupRows(rows []uint32) []uint32 {
	if len(rows) < 2 {
		out := append([]uint32(nil), rows...)
		return out
	}
	work := append([]uint32(nil), rows...)
	radixSortU32(work, make([]uint32, len(work)))
	out := work[:0]
	var last uint32
	for i, v := range work {
		if i > 0 && v == last {
			continue
		}
		out = append(out, v)
		last = v
	}
	return out
}

// radixSortU32 is a stable LSD radix sort (4 x 8-bit passes). scratch must be
// at least len(a); it is reused across calls to avoid large allocations on the
// hot delete path.
func radixSortU32(a, scratch []uint32) {
	src, dst := a, scratch[:len(a)]
	for shift := uint(0); shift < 32; shift += 8 {
		var count [256]int
		for _, v := range src {
			count[byte(v>>shift)]++
		}
		var offset [256]int
		for i := 1; i < 256; i++ {
			offset[i] = offset[i-1] + count[i-1]
		}
		for _, v := range src {
			bucket := byte(v >> shift)
			dst[offset[bucket]] = v
			offset[bucket]++
		}
		src, dst = dst, src
	}
	if &src[0] != &a[0] {
		copy(a, src)
	}
}
