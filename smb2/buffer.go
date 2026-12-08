package smb2

import "encoding/binary"

func read16(b []byte) uint16 {
	return binary.LittleEndian.Uint16(b)
}

func read32(b []byte) uint32 {
	return binary.LittleEndian.Uint32(b)
}

func read64(b []byte) uint64 {
	return binary.LittleEndian.Uint64(b)
}

func put16(b []byte, v uint16) {
	binary.LittleEndian.PutUint16(b, v)
}

func put32(b []byte, v uint32) {
	binary.LittleEndian.PutUint32(b, v)
}

func put64(b []byte, v uint64) {
	binary.LittleEndian.PutUint64(b, v)
}

func fit(b []byte, offset, length int) bool {
	if offset < 0 || length < 0 {
		return false
	}
	end := uint64(offset) + uint64(length)
	return end <= uint64(len(b))
}

func alignUp(n, alignment int) int {
	return (n + alignment - 1) &^ (alignment - 1)
}

func safeAlignUp(n, alignment int) (int, error) {
	if uint64(n) > uint64(maxInt)-uint64(alignment)+1 {
		return 0, ErrLengthOverflow
	}
	return alignUp(n, alignment), nil
}

func aligned(n int) bool {
	return n&(ContextAlignment-1) == 0
}

func padBytes(n, alignment int) int {
	if n%alignment == 0 {
		return 0
	}
	return alignment - n%alignment
}

func appendUint16(b []byte, v uint16) []byte {
	var tmp [2]byte
	put16(tmp[:], v)
	return append(b, tmp[:]...)
}

func appendUint32(b []byte, v uint32) []byte {
	var tmp [4]byte
	put32(tmp[:], v)
	return append(b, tmp[:]...)
}

func appendUint64(b []byte, v uint64) []byte {
	var tmp [8]byte
	put64(tmp[:], v)
	return append(b, tmp[:]...)
}

func putProtocolID(b []byte) {
	b[0] = 0xfe
	b[1] = 'S'
	b[2] = 'M'
	b[3] = 'B'
}
