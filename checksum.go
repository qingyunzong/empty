package ospfv3

import "encoding/binary"

// fletcherSums computes the two Fletcher-16 accumulators over b. Chunks
// of 4105 bytes keep the uint32 accumulators from overflowing, matching
// the algorithm in RFC 2328 Appendix B.
func fletcherSums(b []byte) (c0, c1 uint32) {
	for len(b) > 0 {
		n := len(b)
		if n > 4105 {
			n = 4105
		}
		for _, v := range b[:n] {
			c0 += uint32(v)
			c1 += c0
		}
		c0 %= 255
		c1 %= 255
		b = b[n:]
	}
	return c0, c1
}

// fletcherValid reports whether an LSA carries a valid Fletcher-16
// checksum. The LS age (first two bytes) is excluded; the checksum field
// itself is included and must make both accumulators zero.
func fletcherValid(lsa []byte) bool {
	if len(lsa) < LSAHeaderLen {
		return false
	}
	c0, c1 := fletcherSums(lsa[2:])
	return c0 == 0 && c1 == 0
}

// fletcherChecksum returns the two checksum octets for an LSA whose
// checksum field is already zero. The LSA must include the 20-byte header.
func fletcherChecksum(lsa []byte) (byte, byte) {
	c0, c1 := fletcherSums(lsa[2:])
	n := int64(len(lsa))
	x := (n-17)*int64(c0) - int64(c1)
	x %= 255
	if x <= 0 {
		x += 255
	}
	y := 510 - int64(c0) - x
	if y > 255 {
		y -= 255
	}
	return byte(x), byte(y)
}

// internetChecksum computes the standard 16-bit one's complement checksum
// over b, with the word at checksumOffset treated as zero.
func internetChecksum(b []byte, checksumOffset int) uint16 {
	var sum uint32
	for i := 0; i+1 < len(b); i += 2 {
		if i == checksumOffset {
			continue
		}
		sum += uint32(binary.BigEndian.Uint16(b[i : i+2]))
	}
	if len(b)&1 != 0 {
		sum += uint32(b[len(b)-1]) << 8
	}
	for sum>>16 != 0 {
		sum = (sum & 0xffff) + (sum >> 16)
	}
	return ^uint16(sum)
}

// PacketChecksum returns the checksum that belongs in bytes 12 and 13 of
// an OSPFv3 packet header. It does not modify b.
func PacketChecksum(b []byte) (uint16, error) {
	if len(b) < HeaderLen {
		return 0, at("checksum", 0, ErrShortBuffer)
	}
	return internetChecksum(b, 12), nil
}

// LSAChecksum returns the Fletcher-16 checksum for a complete LSA. The
// checksum field in b is ignored, so b does not need to be zeroed first.
func LSAChecksum(b []byte) (uint16, error) {
	if len(b) < LSAHeaderLen {
		return 0, at("checksum", 0, ErrShortBuffer)
	}
	cp := append([]byte(nil), b...)
	cp[16], cp[17] = 0, 0
	x, y := fletcherChecksum(cp)
	return uint16(x)<<8 | uint16(y), nil
}

// ComputeLSAChecksum is an alias for LSAChecksum.
func ComputeLSAChecksum(b []byte) (uint16, error) { return LSAChecksum(b) }
