package eigrp

import "encoding/binary"

// checksum computes the EIGRP header checksum over data. The two checksum
// octets at Header offsets 2 and 3 are treated as zero, matching RFC 7868
// section 2.3.1 which reuses the IP-style 16-bit one's-complement sum.
func checksum(data []byte) uint16 {
	var sum uint32

	add := func(i int) {
		sum += uint32(binary.BigEndian.Uint16(data[i : i+2]))
	}

	// Prefix up to the checksum field.
	i := 0
	for ; i+1 < 2; i += 2 {
		add(i)
	}
	// Skip the two checksum bytes entirely (they count as zero).
	if len(data) >= HeaderLen {
		i = 4
		for ; i+1 < HeaderLen; i += 2 {
			add(i)
		}
	}
	// Body plus any remaining bytes.
	for ; i+1 < len(data); i += 2 {
		add(i)
	}
	if i < len(data) {
		// Trailing odd byte is padded with a zero low octet.
		sum += uint32(data[i]) << 8
	}

	for sum>>16 != 0 {
		sum = (sum & 0xffff) + (sum >> 16)
	}
	return ^uint16(sum)
}
