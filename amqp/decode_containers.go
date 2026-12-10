package amqp

func decodeList8(data []byte, depth int) (any, int, error) {
	if len(data) < 3 {
		return nil, 0, codecError("truncated list8 header")
	}
	size := int(data[1])
	if size < 1 {
		return nil, 0, codecError("list8 size must include the count byte")
	}
	count := int(data[2])
	if 2+size > len(data) {
		return nil, 0, codecError("list8 body size %d exceeds available bytes", size-1)
	}
	v, _, err := decodeListBody(data[3:2+size], count, depth)
	return v, 2 + size, err
}

func decodeList32(data []byte, depth int) (any, int, error) {
	if len(data) < 9 {
		return nil, 0, codecError("truncated list32 header")
	}
	size := int(be32(data[1:]))
	if size < 4 {
		return nil, 0, codecError("list32 size must include the count word")
	}
	count := int(be32(data[5:]))
	if size-4 > len(data)-9 {
		return nil, 0, codecError("list32 body size %d exceeds available bytes", size-4)
	}
	total := 1 + size
	v, _, err := decodeListBody(data[9:9+(size-4)], count, depth)
	return v, total, err
}

func decodeListBody(body []byte, count, depth int) (List, int, error) {
	if count < 0 {
		return nil, 0, codecError("negative list element count")
	}
	// Preallocation is capped by the bytes actually present, so a hostile
	// count cannot trigger an enormous allocation.
	list := make(List, 0, capAllocation(count, 1, len(body)))
	off := 0
	for i := 0; i < count; i++ {
		if off >= len(body) {
			return nil, 0, codecError("list declares %d elements but body ended at %d", count, i)
		}
		v, n, err := decodeValue(body[off:], depth+1)
		if err != nil {
			return nil, 0, err
		}
		list = append(list, v)
		off += n
	}
	if off != len(body) {
		return nil, 0, codecError("list body has %d trailing bytes after %d elements", len(body)-off, count)
	}
	return list, off, nil
}

func decodeMap8(data []byte, depth int) (any, int, error) {
	if len(data) < 3 {
		return nil, 0, codecError("truncated map8 header")
	}
	size := int(data[1])
	if size < 1 {
		return nil, 0, codecError("map8 size must include the count byte")
	}
	count := int(data[2])
	if 2+size > len(data) {
		return nil, 0, codecError("map8 body size %d exceeds available bytes", size-1)
	}
	v, err := decodeMapBody(data[3:2+size], count, depth)
	return v, 2 + size, err
}

func decodeMap32(data []byte, depth int) (any, int, error) {
	if len(data) < 9 {
		return nil, 0, codecError("truncated map32 header")
	}
	size := int(be32(data[1:]))
	if size < 4 {
		return nil, 0, codecError("map32 size must include the count word")
	}
	count := int(be32(data[5:]))
	if size-4 > len(data)-9 {
		return nil, 0, codecError("map32 body size %d exceeds available bytes", size-4)
	}
	v, err := decodeMapBody(data[9:9+(size-4)], count, depth)
	return v, 1 + size, err
}

func decodeMapBody(body []byte, count, depth int) (Map, error) {
	if count < 0 {
		return nil, codecError("negative map entry count")
	}
	if count%2 != 0 {
		return nil, codecError("map element count %d is odd: keys and values must pair", count)
	}
	m := make(Map, 0, capAllocation(count/2, 2, len(body)))
	off := 0
	for i := 0; i < count; i += 2 {
		if off >= len(body) {
			return nil, codecError("map declares %d entries but body ended early", count/2)
		}
		key, n, err := decodeValue(body[off:], depth+1)
		if err != nil {
			return nil, err
		}
		off += n
		if off >= len(body) {
			return nil, codecError("map key at entry %d has no value", i/2)
		}
		val, n, err := decodeValue(body[off:], depth+1)
		if err != nil {
			return nil, err
		}
		off += n
		for _, p := range m {
			if valuesEqual(p.Key, key) {
				return nil, codecError("duplicate map key")
			}
		}
		m = append(m, Pair{Key: key, Value: val})
	}
	if off != len(body) {
		return nil, codecError("map body has %d trailing bytes", len(body)-off)
	}
	return m, nil
}

func decodeArray8(data []byte, depth int) (any, int, error) {
	if len(data) < 4 {
		return nil, 0, codecError("truncated array8 header")
	}
	size := int(data[1])
	if size < 2 {
		return nil, 0, codecError("array8 size must include count and constructor")
	}
	if 3+size > len(data) {
		return nil, 0, codecError("array8 size %d exceeds available bytes", size)
	}
	count := int(data[2])
	constructor := data[3]
	total := 3 + size
	v, err := decodeArrayBody(data[4:total], count, constructor, depth)
	return v, total, err
}

func decodeArray32(data []byte, depth int) (any, int, error) {
	if len(data) < 10 {
		return nil, 0, codecError("truncated array32 header")
	}
	size := int(be32(data[1:]))
	if size < 5 {
		return nil, 0, codecError("array32 size must include count and constructor")
	}
	if 5+size > len(data) {
		return nil, 0, codecError("array32 size %d exceeds available bytes", size)
	}
	count := int(be32(data[5:]))
	constructor := data[9]
	total := 5 + size
	v, err := decodeArrayBody(data[10:total], count, constructor, depth)
	return v, total, err
}

func decodeArrayBody(body []byte, count int, constructor byte, depth int) (*Array, error) {
	if count < 0 {
		return nil, codecError("negative array element count")
	}
	elements := make([]any, 0, capAllocation(count, 1, len(body)))

	if constructor == codeDescribed {
		// Described array: every element repeats 0x00 + the same descriptor.
		var sharedDesc any
		off := 0
		for i := 0; i < count; i++ {
			if off >= len(body) {
				return nil, codecError("array declares %d elements but body ended at %d", count, i)
			}
			if body[off] != codeDescribed {
				return nil, codecError("described array element missing 0x00 marker")
			}
			desc, dn, err := decodeValue(body[off+1:], depth+1)
			if err != nil {
				return nil, err
			}
			if i == 0 {
				sharedDesc = desc
			} else if !valuesEqual(desc, sharedDesc) {
				return nil, codecError("described array elements must share one descriptor")
			}
			off += 1 + dn
			if off >= len(body) {
				return nil, codecError("described array element %d has no value", i)
			}
			val, vn, err := decodeValue(body[off:], depth+1)
			if err != nil {
				return nil, err
			}
			elements = append(elements, &Described{Descriptor: desc, Value: val})
			off += vn
		}
		if off != len(body) {
			return nil, codecError("described array body has %d trailing bytes", len(body)-off)
		}
		return &Array{Elements: elements}, nil
	}

	width := fixedWidth(constructor)
	off := 0
	for i := 0; i < count; i++ {
		if off >= len(body) {
			return nil, codecError("array declares %d elements but body ended at %d", count, i)
		}
		if width > 0 {
			if len(body)-off < width {
				return nil, codecError("array element %d truncated", i)
			}
			v, err := decodeFixedElement(body[off:off+width], constructor)
			if err != nil {
				return nil, err
			}
			elements = append(elements, v)
			off += width
			continue
		}
		// Variable/container element: re-inject the shared constructor so
		// the regular value decoder handles sizes. A temporary backing
		// array keeps this allocation bounded and avoids mutating body.
		withCode := make([]byte, 1+len(body)-off)
		withCode[0] = constructor
		copy(withCode[1:], body[off:])
		v, n, err := decodeValue(withCode, depth+1)
		if err != nil {
			return nil, err
		}
		elements = append(elements, v)
		off += n - 1
	}
	if off != len(body) {
		return nil, codecError("array body has %d trailing bytes", len(body)-off)
	}
	return &Array{Elements: elements}, nil
}

func decodeFixedElement(raw []byte, code byte) (any, error) {
	switch code {
	case codeUByte:
		return UByte(raw[0]), nil
	case codeByte:
		return Byte(raw[0]), nil
	case codeUShort:
		return UShort(be16(raw)), nil
	case codeShort:
		return Short(be16(raw)), nil
	case codeUInt:
		return UInt(be32(raw)), nil
	case codeInt:
		return Int(int32(be32(raw))), nil
	case codeULong:
		return ULong(be64(raw)), nil
	case codeLong:
		return Long(int64(be64(raw))), nil
	case codeFloat:
		return Float(float32fromBits(be32(raw))), nil
	case codeDouble:
		return Double(float64fromBits(be64(raw))), nil
	case codeChar:
		return Char(rune(be32(raw))), nil
	case codeTimestamp:
		return Timestamp(timestampMilli(be64(raw))), nil
	case codeDecimal32:
		return Decimal32(be32(raw)), nil
	case codeDecimal64:
		return Decimal64(be64(raw)), nil
	case codeUUID:
		var u UUID
		copy(u[:], raw)
		return u, nil
	case codeDecimal128:
		var d Decimal128
		copy(d[:], raw)
		return d, nil
	default:
		return nil, codecError("array constructor 0x%02x is not fixed width", code)
	}
}

func decodeDescribed(data []byte, depth int) (any, int, error) {
	// data[0] == 0x00
	desc, dn, err := decodeValue(data[1:], depth+1)
	if err != nil {
		return nil, 0, err
	}
	rest := data[1+dn:]
	if len(rest) == 0 {
		return nil, 0, codecError("described type has a descriptor but no value")
	}
	// Known ULONG descriptors decode straight into typed composites.
	if code, ok := desc.(ULong); ok {
		if factory := registry[code]; factory != nil {
			v, vn, err := decodeValue(rest, depth+1)
			if err != nil {
				return nil, 0, err
			}
			list, ok := v.(List)
			if !ok {
				return nil, 0, codecError("composite descriptor 0x%x must wrap a list, got %T", code, v)
			}
			c := factory()
			if err := c.UnmarshalAMQP(list); err != nil {
				return nil, 0, err
			}
			return c, 1 + dn + vn, nil
		}
	}
	v, vn, err := decodeValue(rest, depth+1)
	if err != nil {
		return nil, 0, err
	}
	return &Described{Descriptor: desc, Value: v}, 1 + dn + vn, nil
}
