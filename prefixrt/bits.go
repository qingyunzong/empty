package prefixrt

// Addr is a fixed-size 16-byte address. IPv4 addresses occupy the low 4
// bytes; IPv6 addresses use all 16 bytes. Using a value type (no pointer, no
// slice) keeps hot-path lookups free of heap allocations.
type Addr [16]byte

// bit returns the bit at position i (MSB-first, 0-based).
func (a Addr) bit(i int) byte {
	return (a[i>>3] >> (7 - uint(i&7))) & 1
}

// matchPrefix reports whether the first klen bits of a equal those of p.
func (a Addr) matchPrefix(p Addr, klen int) bool {
	if klen == 0 {
		return true
	}
	full := klen >> 3
	for i := 0; i < full; i++ {
		if a[i] != p[i] {
			return false
		}
	}
	if rem := klen & 7; rem != 0 {
		mask := byte(0xFF << (8 - uint(rem)))
		if (a[full] & mask) != (p[full] & mask) {
			return false
		}
	}
	return true
}

// commonPrefixLen returns the length of the common bit prefix of a and b,
// stopping at maxBits. It compares whole bytes first and only inspects the
// final partial byte bit-by-bit, which keeps Patricia trie inserts cheap.
func commonPrefixLen(a, b Addr, maxBits int) int {
	if maxBits <= 0 {
		return 0
	}
	full := maxBits >> 3
	i := 0
	for ; i < full; i++ {
		x := a[i] ^ b[i]
		if x != 0 {
			return i*8 + leadingZeros8(x)
		}
	}
	n := full * 8
	if rem := maxBits & 7; rem != 0 {
		for k := 0; k < rem; k++ {
			if a.bit(n+k) != b.bit(n+k) {
				return n + k
			}
		}
		n += rem
	}
	return n
}

func leadingZeros8(x byte) int {
	n := 0
	if x&0xF0 == 0 {
		n += 4
		x <<= 4
	}
	if x&0xC0 == 0 {
		n += 2
		x <<= 2
	}
	if x&0x80 == 0 {
		n++
	}
	return n
}

// subBits returns a copy of a covering the half-open bit range [start, end).
func subBits(a Addr, start, end int) Addr {
	var out Addr
	if end <= start {
		return out
	}
	length := end - start
	outByte := 0
	for bitPos := start; bitPos < end; bitPos++ {
		if a.bit(bitPos) == 1 {
			out[outByte>>3] |= 1 << (7 - uint(outByte&7))
		}
		outByte++
		if outByte == length {
			break
		}
	}
	return out
}
