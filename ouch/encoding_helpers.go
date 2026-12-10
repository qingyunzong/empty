package ouch

// 大端序（network byte order）定长整数读写辅助。
// 手动内联实现以避免 encoding/binary 的反射与接口开销，满足低延迟吞吐要求。

func u16(p []byte) uint16 {
	return uint16(p[0])<<8 | uint16(p[1])
}

func u32(p []byte) uint32 {
	return uint32(p[0])<<24 | uint32(p[1])<<16 | uint32(p[2])<<8 | uint32(p[3])
}

func u64(p []byte) uint64 {
	return uint64(p[0])<<56 | uint64(p[1])<<48 | uint64(p[2])<<40 | uint64(p[3])<<32 |
		uint64(p[4])<<24 | uint64(p[5])<<16 | uint64(p[6])<<8 | uint64(p[7])
}

func putU16(p []byte, v uint16) {
	p[0] = byte(v >> 8)
	p[1] = byte(v)
}

func putU32(p []byte, v uint32) {
	p[0] = byte(v >> 24)
	p[1] = byte(v >> 16)
	p[2] = byte(v >> 8)
	p[3] = byte(v)
}

func putU64(p []byte, v uint64) {
	p[0] = byte(v >> 56)
	p[1] = byte(v >> 48)
	p[2] = byte(v >> 40)
	p[3] = byte(v >> 32)
	p[4] = byte(v >> 24)
	p[5] = byte(v >> 16)
	p[6] = byte(v >> 8)
	p[7] = byte(v)
}
