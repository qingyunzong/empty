package zcl

import "fmt"

func decodeComposite(r *Reader, t DataType, depth int) (any, error) {
	count, err := r.ReadUint16()
	if err != nil {
		return nil, err
	}
	comp := Composite{}
	if t == TypeArray {
		id, err := r.ReadUint8()
		if err != nil {
			return nil, err
		}
		elemType := DataType(id)
		if !elemType.valid() {
			return nil, fmt.Errorf("%w: array element 0x%02x", ErrUnknownType, id)
		}
		comp.ElementType = elemType
	}
	// Every member occupies at least one wire byte, so a count greater than the
	// remaining bytes can never be satisfied and is rejected up front.
	if int(count) > r.Remaining() {
		return nil, fmt.Errorf("%w: composite count %d", ErrTruncated, count)
	}
	comp.Members = make([]Element, 0, count)
	for i := uint16(0); i < count; i++ {
		memberType := comp.ElementType
		if t != TypeArray {
			id, err := r.ReadUint8()
			if err != nil {
				return nil, err
			}
			memberType = DataType(id)
		}
		value, err := decodeValue(r, memberType, depth+1)
		if err != nil {
			return nil, err
		}
		comp.Members = append(comp.Members, Element{Type: memberType, Value: value})
	}
	return comp, nil
}

// readUnsigned consumes width little-endian bytes (1..8) and returns the value
// in a uint64. The width is guaranteed valid by FixedSize.
func readUnsigned(r *Reader, width int) (uint64, error) {
	if err := r.need(width); err != nil {
		return 0, err
	}
	var v uint64
	for i := 0; i < width; i++ {
		v |= uint64(r.buf[r.pos+i]) << (8 * i)
	}
	r.pos += width
	return v, nil
}

// signExtend interprets raw as a bits-wide two's-complement signed integer.
func signExtend(raw uint64, bits uint) int64 {
	if bits >= 64 {
		return int64(raw)
	}
	mask := uint64(1) << (bits - 1)
	raw &= (uint64(1) << bits) - 1
	if raw&mask != 0 {
		raw |= ^((uint64(1) << bits) - 1)
	}
	return int64(raw)
}
