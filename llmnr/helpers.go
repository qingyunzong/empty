package llmnr

func beUint16(b []byte) uint16 {
	return uint16(b[0])<<8 | uint16(b[1])
}

func beUint32(b []byte) uint32 {
	return uint32(b[0])<<24 | uint32(b[1])<<16 |
		uint32(b[2])<<8 | uint32(b[3])
}

func putBeUint16(b []byte, value uint16) {
	b[0] = byte(value >> 8)
	b[1] = byte(value)
}

func putBeUint32(b []byte, value uint32) {
	b[0] = byte(value >> 24)
	b[1] = byte(value >> 16)
	b[2] = byte(value >> 8)
	b[3] = byte(value)
}

// appendBeUint16 appends a big-endian uint16 and returns the extended slice.
func appendBeUint16(buf []byte, value uint16) []byte {
	return append(buf, byte(value>>8), byte(value))
}

// appendBeUint32 appends a big-endian uint32 and returns the extended slice.
func appendBeUint32(buf []byte, value uint32) []byte {
	return append(buf,
		byte(value>>24), byte(value>>16), byte(value>>8), byte(value))
}
