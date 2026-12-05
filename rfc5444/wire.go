package rfc5444

import "encoding/binary"

type wireReader struct {
	data []byte
	pos  int
}

func (r *wireReader) remaining() int {
	return len(r.data) - r.pos
}

func (r *wireReader) readByte(element string, offset int) (byte, error) {
	if r.pos >= len(r.data) {
		return 0, parseErrorf(element, offset+r.pos, "%w: need 1 octet", ErrTruncated)
	}
	value := r.data[r.pos]
	r.pos++
	return value, nil
}

func (r *wireReader) readUint16(element string, offset int) (uint16, error) {
	if r.pos+2 > len(r.data) {
		return 0, parseErrorf(element, offset+r.pos, "%w: need 2 octets", ErrTruncated)
	}
	value := binary.BigEndian.Uint16(r.data[r.pos:])
	r.pos += 2
	return value, nil
}

func (r *wireReader) readBytes(element string, offset int, n int) ([]byte, error) {
	if n < 0 || r.pos+n > len(r.data) {
		return nil, parseErrorf(element, offset+r.pos, "%w: need %d octets", ErrTruncated, n)
	}
	value := make([]byte, n)
	copy(value, r.data[r.pos:r.pos+n])
	r.pos += n
	return value, nil
}

func appendUint16(out []byte, value uint16) []byte {
	var encoded [2]byte
	binary.BigEndian.PutUint16(encoded[:], value)
	return append(out, encoded[:]...)
}

func copyBytes(value []byte) []byte {
	if value == nil {
		return nil
	}
	copied := make([]byte, len(value))
	copy(copied, value)
	return copied
}
