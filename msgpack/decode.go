package msgpack

import (
	"math"
	"time"
)

// cursor 是纯值类型的有界读取游标。任何越界读取都返回 errShort，
// 由上层转换为语义化错误；游标本身绝不会索引越界。
type cursor struct {
	buf []byte
	pos int
}

func (c *cursor) remaining() int { return len(c.buf) - c.pos }

func (c *cursor) byte() (byte, error) {
	if c.pos >= len(c.buf) {
		return 0, errShort
	}
	b := c.buf[c.pos]
	c.pos++
	return b, nil
}

func (c *cursor) n(n int) ([]byte, error) {
	if n < 0 || c.pos+n > len(c.buf) {
		return nil, errShort
	}
	out := c.buf[c.pos : c.pos+n]
	c.pos += n
	return out, nil
}

func (c *cursor) u16() (uint16, error) {
	b, err := c.n(2)
	if err != nil {
		return 0, err
	}
	return uint16(b[0])<<8 | uint16(b[1]), nil
}

func (c *cursor) u32() (uint32, error) {
	b, err := c.n(4)
	if err != nil {
		return 0, err
	}
	return uint32(b[0])<<24 | uint32(b[1])<<16 | uint32(b[2])<<8 | uint32(b[3]), nil
}

func (c *cursor) u64() (uint64, error) {
	b, err := c.n(8)
	if err != nil {
		return 0, err
	}
	var u uint64
	for _, x := range b {
		u = u<<8 | uint64(x)
	}
	return u, nil
}

// need 校验声明的长度是否落在剩余字节内，防止长度字段写穿缓冲。
func (c *cursor) need(n int) error {
	if n < 0 || n > c.remaining() {
		return ErrLengthOverflow
	}
	return nil
}

// safeMul 做溢出安全的整数乘法，溢出时返回一个必然超过任何缓冲长度的值，
// 交由 need 统一拒绝。
func safeMul(a, b int) int {
	if a != 0 && b > (1<<31-1)/a {
		return 1<<31 - 1
	}
	return a * b
}

// Decode 从 buf 解码恰好一个 MessagePack 值。
// 返回值以及消费的字节数；数据不足返回 ErrTruncated，任何畸形都返回对应显式错误。
func Decode(buf []byte) (Value, int, error) {
	c := cursor{buf: buf}
	v, err := decodeValue(&c, 0)
	if err != nil {
		return Value{}, 0, mapEngineError(err)
	}
	return v, c.pos, nil
}

func mapEngineError(err error) error {
	if err == errShort {
		return ErrTruncated
	}
	return err
}

func decodeValue(c *cursor, depth int) (Value, error) {
	if depth > MaxDepth {
		return Value{}, ErrDepthExceeded
	}
	b, err := c.byte()
	if err != nil {
		return Value{}, err
	}
	switch {
	case b <= 0x7f:
		return Value{Kind: KindInt, Int: int64(b)}, nil
	case b >= 0xe0:
		return Value{Kind: KindInt, Int: int64(int8(b))}, nil
	case b >= 0x80 && b <= 0x8f:
		return decodeMap(c, int(b&0x0f), depth)
	case b >= 0x90 && b <= 0x9f:
		return decodeArray(c, int(b&0x0f), depth)
	case b >= 0xa0 && b <= 0xbf:
		return decodeString(c, int(b&0x1f))
	}

	switch b {
	case 0xc0:
		return Value{Kind: KindNil}, nil
	case 0xc1:
		return Value{}, ErrInvalidByte
	case 0xc2:
		return Value{Kind: KindBool, Bool: false}, nil
	case 0xc3:
		return Value{Kind: KindBool, Bool: true}, nil
	case 0xc4:
		n, err := c.byte()
		if err != nil {
			return Value{}, err
		}
		return decodeBinary(c, int(n))
	case 0xc5:
		n, err := c.u16()
		if err != nil {
			return Value{}, err
		}
		return decodeBinary(c, int(n))
	case 0xc6:
		n, err := c.u32()
		if err != nil {
			return Value{}, err
		}
		return decodeBinary(c, int(n))
	case 0xc7:
		n, err := c.byte()
		if err != nil {
			return Value{}, err
		}
		return decodeExt(c, int(n))
	case 0xc8:
		n, err := c.u16()
		if err != nil {
			return Value{}, err
		}
		return decodeExt(c, int(n))
	case 0xc9:
		n, err := c.u32()
		if err != nil {
			return Value{}, err
		}
		return decodeExt(c, int(n))
	case 0xca:
		bits, err := c.u32()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindFloat, Float: float64(math.Float32frombits(bits))}, nil
	case 0xcb:
		bits, err := c.u64()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindFloat, Float: math.Float64frombits(bits)}, nil
	case 0xcc:
		x, err := c.byte()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindUint, Uint: uint64(x)}, nil
	case 0xcd:
		x, err := c.u16()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindUint, Uint: uint64(x)}, nil
	case 0xce:
		x, err := c.u32()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindUint, Uint: uint64(x)}, nil
	case 0xcf:
		x, err := c.u64()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindUint, Uint: x}, nil
	case 0xd0:
		x, err := c.byte()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindInt, Int: int64(int8(x))}, nil
	case 0xd1:
		x, err := c.u16()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindInt, Int: int64(int16(x))}, nil
	case 0xd2:
		x, err := c.u32()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindInt, Int: int64(int32(x))}, nil
	case 0xd3:
		x, err := c.u64()
		if err != nil {
			return Value{}, err
		}
		return Value{Kind: KindInt, Int: int64(x)}, nil
	case 0xd4:
		return decodeExt(c, 1)
	case 0xd5:
		return decodeExt(c, 2)
	case 0xd6:
		return decodeExt(c, 4)
	case 0xd7:
		return decodeExt(c, 8)
	case 0xd8:
		return decodeExt(c, 16)
	case 0xd9:
		n, err := c.byte()
		if err != nil {
			return Value{}, err
		}
		return decodeString(c, int(n))
	case 0xda:
		n, err := c.u16()
		if err != nil {
			return Value{}, err
		}
		return decodeString(c, int(n))
	case 0xdb:
		n, err := c.u32()
		if err != nil {
			return Value{}, err
		}
		return decodeString(c, int(n))
	case 0xdc:
		n, err := c.u16()
		if err != nil {
			return Value{}, err
		}
		return decodeArray(c, int(n), depth)
	case 0xdd:
		n, err := c.u32()
		if err != nil {
			return Value{}, err
		}
		return decodeArray(c, int(n), depth)
	case 0xde:
		n, err := c.u16()
		if err != nil {
			return Value{}, err
		}
		return decodeMap(c, int(n), depth)
	case 0xdf:
		n, err := c.u32()
		if err != nil {
			return Value{}, err
		}
		return decodeMap(c, int(n), depth)
	default:
		return Value{}, ErrInvalidByte
	}
}

func decodeString(c *cursor, length int) (Value, error) {
	if err := c.need(length); err != nil {
		return Value{}, err
	}
	raw, err := c.n(length)
	if err != nil {
		return Value{}, err
	}
	return Value{Kind: KindString, Str: string(raw)}, nil
}

func decodeBinary(c *cursor, length int) (Value, error) {
	if err := c.need(length); err != nil {
		return Value{}, err
	}
	raw, err := c.n(length)
	if err != nil {
		return Value{}, err
	}
	v := Value{Kind: KindBinary}
	v.Bin = append(v.Bin, raw...)
	return v, nil
}

func decodeArray(c *cursor, count int, depth int) (Value, error) {
	// 每个元素至少占 1 字节，先做整段预算校验，声明数量冲出剩余字节时立即拒绝。
	if err := c.need(safeMul(count, 1)); err != nil {
		return Value{}, err
	}
	items := make([]Value, 0, count)
	for i := 0; i < count; i++ {
		child, err := decodeValue(c, depth+1)
		if err != nil {
			return Value{}, err
		}
		items = append(items, child)
	}
	return Value{Kind: KindArray, Array: items}, nil
}

func decodeMap(c *cursor, pairs int, depth int) (Value, error) {
	// 每个键值对至少占 2 字节。
	if err := c.need(safeMul(pairs, 2)); err != nil {
		return Value{}, err
	}
	entries := make([]MapEntry, 0, pairs)
	for i := 0; i < pairs; i++ {
		key, err := decodeValue(c, depth+1)
		if err != nil {
			return Value{}, err
		}
		val, err := decodeValue(c, depth+1)
		if err != nil {
			return Value{}, err
		}
		entries = append(entries, MapEntry{Key: key, Value: val})
	}
	return Value{Kind: KindMap, Map: entries}, nil
}

func decodeExt(c *cursor, length int) (Value, error) {
	// 1 字节类型号 + length 字节 payload，先整体校验再读取。
	if err := c.need(1 + length); err != nil {
		return Value{}, err
	}
	typ, err := c.byte()
	if err != nil {
		return Value{}, err
	}
	raw, err := c.n(length)
	if err != nil {
		return Value{}, err
	}
	if int8(typ) == -1 {
		ts, ok := decodeTimestamp(raw)
		if !ok {
			return Value{}, ErrInvalidTimestamp
		}
		return Value{Kind: KindTimestamp, Timestamp: ts}, nil
	}
	v := Value{Kind: KindExt}
	v.Ext.Type = int8(typ)
	v.Ext.Data = append(v.Ext.Data, raw...)
	return v, nil
}

// decodeTimestamp 实现 MessagePack timestamp 扩展的 4/8/16 字节三种合法形态。
func decodeTimestamp(raw []byte) (time.Time, bool) {
	switch len(raw) {
	case 4:
		sec := uint64(uint32(raw[0])<<24 | uint32(raw[1])<<16 | uint32(raw[2])<<8 | uint32(raw[3]))
		return time.Unix(int64(sec), 0).UTC(), true
	case 8:
		hi := uint64(uint32(raw[0])<<24 | uint32(raw[1])<<16 | uint32(raw[2])<<8 | uint32(raw[3]))
		var lo uint64
		for i := 4; i < 8; i++ {
			lo = lo<<8 | uint64(raw[i])
		}
		nsec := hi >> 2
		if nsec > uint64(999_999_999) {
			return time.Time{}, false
		}
		sec := (hi&0x3)<<32 | lo
		return time.Unix(int64(sec), int64(nsec)).UTC(), true
	case 12:
		var nsec uint64
		for i := 0; i < 4; i++ {
			nsec = nsec<<8 | uint64(raw[i])
		}
		if nsec > uint64(999_999_999) {
			return time.Time{}, false
		}
		var sec uint64
		for i := 4; i < 12; i++ {
			sec = sec<<8 | uint64(raw[i])
		}
		return time.Unix(int64(sec), int64(nsec)).UTC(), true
	default:
		return time.Time{}, false
	}
}
