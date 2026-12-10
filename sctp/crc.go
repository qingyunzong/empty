package sctp

import (
	"encoding/binary"
	"hash/crc32"
)

// castagnoliTable selects the CRC-32C polynomial (RFC 4960 section 6.8). On
// amd64/arm64 the standard library accelerates this table with hardware
// instructions, so checksumming stays on the hot path without allocations.
var castagnoliTable = crc32.MakeTable(crc32.Castagnoli)

var zeroChecksumField [4]byte

// recomputeChecksum calculates the CRC-32C over a full packet while treating
// the checksum field at bytes 8..11 as zero, as required by RFC 4960.
func recomputeChecksum(packet []byte) uint32 {
	crc := crc32.Update(0, castagnoliTable, packet[:8])
	crc = crc32.Update(crc, castagnoliTable, zeroChecksumField[:])
	crc = crc32.Update(crc, castagnoliTable, packet[CommonHeaderLength:])
	return crc
}

// Checksum returns the CRC-32C checksum for a packet. The stored checksum
// field is ignored (treated as zero) during computation.
func Checksum(packet []byte) (uint32, error) {
	var err error
	defer recoverError(&err)
	if len(packet) < CommonHeaderLength {
		return 0, ErrShortPacket
	}
	return recomputeChecksum(packet), nil
}

// VerifyChecksum reports whether the checksum stored in the packet matches the
// recomputed CRC-32C value.
func VerifyChecksum(packet []byte) (bool, error) {
	var err error
	defer recoverError(&err)
	if len(packet) < CommonHeaderLength {
		return false, ErrShortPacket
	}
	stored := binary.BigEndian.Uint32(packet[8:])
	return stored == recomputeChecksum(packet), nil
}
