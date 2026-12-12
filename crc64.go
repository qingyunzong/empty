package rdb

import "encoding/binary"

// Redis uses CRC-64/Jones: reflected polynomial 0x95ac9329ac4bc9b5,
// initial value zero and no final xor. The reference check value for
// "123456789" is 0xe9c6d914c4b8d9ca.
const redisCRC64Poly = 0x95ac9329ac4bc9b5

var crc64Tables = makeCRC64Tables()

func makeCRC64Tables() [8][256]uint64 {
	var t [8][256]uint64
	for i := 0; i < 256; i++ {
		crc := uint64(i)
		for j := 0; j < 8; j++ {
			if crc&1 != 0 {
				crc = (crc >> 1) ^ redisCRC64Poly
			} else {
				crc >>= 1
			}
		}
		t[0][i] = crc
	}
	for i := 1; i < 8; i++ {
		for j := 0; j < 256; j++ {
			crc := t[i-1][j]
			t[i][j] = (crc >> 8) ^ t[0][byte(crc)]
		}
	}
	return t
}

func crc64Update(crc uint64, p []byte) uint64 {
	for len(p) >= 8 {
		crc ^= binary.LittleEndian.Uint64(p)
		crc = crc64Tables[7][byte(crc)] ^
			crc64Tables[6][byte(crc>>8)] ^
			crc64Tables[5][byte(crc>>16)] ^
			crc64Tables[4][byte(crc>>24)] ^
			crc64Tables[3][byte(crc>>32)] ^
			crc64Tables[2][byte(crc>>40)] ^
			crc64Tables[1][byte(crc>>48)] ^
			crc64Tables[0][byte(crc>>56)]
		p = p[8:]
	}
	for _, b := range p {
		crc = crc64Tables[0][byte(crc)^b] ^ (crc >> 8)
	}
	return crc
}
