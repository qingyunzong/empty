package amqp

func encodeComposite(dst []byte, c Composite, depth int) ([]byte, error) {
	fields, err := c.Fields()
	if err != nil {
		return nil, err
	}
	dst = append(dst, codeDescribed)
	if dst, err = encodeValue(dst, c.Descriptor(), depth+1); err != nil {
		return nil, err
	}
	if len(fields) == 0 {
		return append(dst, codeList0), nil
	}
	return encodeList(dst, List(fields), depth+1)
}

func encodeDescribed(dst []byte, d *Described, depth int) ([]byte, error) {
	dst = append(dst, codeDescribed)
	var err error
	if dst, err = encodeValue(dst, d.Descriptor, depth+1); err != nil {
		return nil, err
	}
	return encodeValue(dst, d.Value, depth+1)
}

func encodeBody(items []any, depth int) ([]byte, error) {
	var body []byte
	for _, item := range items {
		var err error
		body, err = encodeValue(body, item, depth+1)
		if err != nil {
			return nil, err
		}
	}
	return body, nil
}

func encodeList(dst []byte, list List, depth int) ([]byte, error) {
	if len(list) == 0 {
		return append(dst, codeList0), nil
	}
	body, err := encodeBody(list, depth)
	if err != nil {
		return nil, err
	}
	if len(body)+1 <= 0xff {
		dst = append(dst, codeList8, byte(len(body)+1), byte(len(list)))
	} else {
		dst = append(dst, codeList32, 0, 0, 0, 0, 0, 0, 0, 0)
		putUint(dst[len(dst)-8:], uint64(len(body)+5), 4)
		putUint(dst[len(dst)-4:], uint64(len(list)), 4)
	}
	return append(dst, body...), nil
}

func encodeMap(dst []byte, m Map, depth int) ([]byte, error) {
	seen := make(map[uint64][]int, len(m))
	items := make([]any, 0, len(m)*2)
	for idx, p := range m {
		keyBytes, err := MarshalValue(p.Key)
		if err != nil {
			return nil, err
		}
		fp := hashBytes(keyBytes)
		for _, prior := range seen[fp] {
			if valuesEqual(m[prior].Key, p.Key) {
				return nil, codecError("duplicate map key")
			}
		}
		seen[fp] = append(seen[fp], idx)
		items = append(items, p.Key, p.Value)
	}
	if len(m) == 0 {
		// Empty map: 8-bit form, size 1, count 0.
		return append(dst, codeMap8, 0x01, 0x00), nil
	}
	body, err := encodeBody(items, depth)
	if err != nil {
		return nil, err
	}
	if len(body)+1 <= 0xff {
		dst = append(dst, codeMap8, byte(len(body)+1), byte(len(items)))
	} else {
		dst = append(dst, codeMap32, 0, 0, 0, 0, 0, 0, 0, 0)
		putUint(dst[len(dst)-8:], uint64(len(body)+5), 4)
		putUint(dst[len(dst)-4:], uint64(len(items)), 4)
	}
	return append(dst, body...), nil
}

func hashBytes(b []byte) uint64 {
	// FNV-1a keeps duplicate detection allocation free for the common case.
	const offset, prime = uint64(14695981039346656037), uint64(1099511628211)
	h := offset
	for _, c := range b {
		h ^= uint64(c)
		h *= prime
	}
	return h
}

// elementConstructor reports the AMQP constructor code and, for described
// elements, their shared descriptor.
func elementConstructor(v any) (byte, any, error) {
	switch t := v.(type) {
	case nil:
		return codeNull, nil, nil
	case bool:
		return codeBool, nil, nil
	case UByte:
		return codeUByte, nil, nil
	case Byte:
		return codeByte, nil, nil
	case UShort:
		return codeUShort, nil, nil
	case Short:
		return codeShort, nil, nil
	case UInt:
		return codeUInt, nil, nil
	case Int:
		return codeInt, nil, nil
	case ULong:
		return codeULong, nil, nil
	case Long:
		return codeLong, nil, nil
	case Float:
		return codeFloat, nil, nil
	case Double:
		return codeDouble, nil, nil
	case Decimal32:
		return codeDecimal32, nil, nil
	case Decimal64:
		return codeDecimal64, nil, nil
	case Decimal128:
		return codeDecimal128, nil, nil
	case Char:
		return codeChar, nil, nil
	case Timestamp:
		return codeTimestamp, nil, nil
	case UUID:
		return codeUUID, nil, nil
	case Binary:
		return codeVbin8, nil, nil
	case string:
		return codeStr8, nil, nil
	case Symbol:
		return codeSym8, nil, nil
	case Composite:
		return codeList32, t.Descriptor(), nil
	case *Described:
		if t == nil {
			return 0, nil, codecError("nil described array element")
		}
		return codeList32, t.Descriptor, nil
	case Described:
		return codeList32, t.Descriptor, nil
	case List:
		return codeList32, nil, nil
	case Map:
		return codeMap32, nil, nil
	default:
		return 0, nil, codecError("array element of unsupported Go type %T", v)
	}
}
