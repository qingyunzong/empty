package msgpack

import (
	"io"
	"math"
	"time"
)

// Marshal 把一个 Value 编码为 MessagePack 字节流（独立切片）。
func Marshal(v Value) ([]byte, error) {
	enc := NewEncoder(nil)
	if err := enc.Encode(v); err != nil {
		return nil, err
	}
	if len(enc.buf) > MaxBuffer {
		return nil, ErrValueTooLarge
	}
	return append([]byte(nil), enc.buf...), nil
}

// Encoder 向 io.Writer 追加编码 MessagePack 值。可复用，单 goroutine 使用。
type Encoder struct {
	w   io.Writer
	buf []byte
}

// NewEncoder 创建写入 w 的编码器；w 为 nil 时仅累积在内部缓冲，配合 Marshal 使用。
func NewEncoder(w io.Writer) *Encoder {
	return &Encoder{w: w}
}

// Encode 写入一个完整值。
func (e *Encoder) Encode(v Value) error {
	start := len(e.buf)
	if err := e.encodeValue(v, 0); err != nil {
		e.buf = e.buf[:start]
		return err
	}
	if e.w != nil {
		if _, err := e.w.Write(e.buf[start:]); err != nil {
			e.buf = e.buf[:start]
			return err
		}
		e.buf = e.buf[:start]
	}
	return nil
}

func (e *Encoder) write(b ...byte) { e.buf = append(e.buf, b...) }

func (e *Encoder) encodeValue(v Value, depth int) error {
	if depth > MaxDepth {
		return ErrDepthExceeded
	}
	switch v.Kind {
	case KindNil:
		e.write(0xc0)
	case KindBool:
		if v.Bool {
			e.write(0xc3)
		} else {
			e.write(0xc2)
		}
	case KindInt:
		e.encodeInt(v.Int)
	case KindUint:
		e.encodeUint(v.Uint)
	case KindFloat:
		e.encodeFloat(v.Float)
	case KindString:
		if err := e.encodeString(v.Str); err != nil {
			return err
		}
	case KindBinary:
		if err := e.encodeBinary(v.Bin); err != nil {
			return err
		}
	case KindArray:
		if err := e.encodeContainerHeader(0x90, 0xdc, 0xdd, len(v.Array)); err != nil {
			return err
		}
		for _, item := range v.Array {
			if err := e.encodeValue(item, depth+1); err != nil {
				return err
			}
		}
	case KindMap:
		if err := e.encodeContainerHeader(0x80, 0xde, 0xdf, len(v.Map)); err != nil {
			return err
		}
		for _, ent := range v.Map {
			if err := e.encodeValue(ent.Key, depth+1); err != nil {
				return err
			}
			if err := e.encodeValue(ent.Value, depth+1); err != nil {
				return err
			}
		}
	case KindExt:
		if err := e.encodeExt(v.Ext.Type, v.Ext.Data); err != nil {
			return err
		}
	case KindTimestamp:
		data, ok := encodeTimestamp(v.Timestamp)
		if !ok {
			return ErrInvalidTimestamp
		}
		if err := e.encodeExt(-1, data); err != nil {
			return err
		}
	default:
		return ErrInvalidByte
	}
	return nil
}

func (e *Encoder) encodeInt(i int64) {
	switch {
	case i >= 0 && i <= 0x7f:
		e.write(byte(i))
	case i < 0 && i >= -32:
		e.write(byte(i))
	case i >= math.MinInt8 && i <= math.MaxInt8:
		e.write(0xd0, byte(i))
	case i >= math.MinInt16 && i <= math.MaxInt16:
		e.write(0xd1, byte(i>>8), byte(i))
	case i >= math.MinInt32 && i <= math.MaxInt32:
		e.write(0xd2, byte(i>>24), byte(i>>16), byte(i>>8), byte(i))
	default:
		e.write(0xd3,
			byte(i>>56), byte(i>>48), byte(i>>40), byte(i>>32),
			byte(i>>24), byte(i>>16), byte(i>>8), byte(i))
	}
}

func (e *Encoder) encodeUint(u uint64) {
	switch {
	case u == 0:
		e.write(0xcc, 0x00)
	case u <= math.MaxUint8:
		e.write(0xcc, byte(u))
	case u <= math.MaxUint16:
		e.write(0xcd, byte(u>>8), byte(u))
	case u <= math.MaxUint32:
		e.write(0xce, byte(u>>24), byte(u>>16), byte(u>>8), byte(u))
	default:
		e.write(0xcf,
			byte(u>>56), byte(u>>48), byte(u>>40), byte(u>>32),
			byte(u>>24), byte(u>>16), byte(u>>8), byte(u))
	}
}

func (e *Encoder) encodeFloat(f float64) {
	bits := math.Float64bits(f)
	e.write(0xcb,
		byte(bits>>56), byte(bits>>48), byte(bits>>40), byte(bits>>32),
		byte(bits>>24), byte(bits>>16), byte(bits>>8), byte(bits))
}

func (e *Encoder) encodeContainerHeader(fix byte, h16, h32 byte, n int) error {
	switch {
	case n <= 0x0f:
		e.write(fix | byte(n))
	case n <= math.MaxUint16:
		e.write(h16, byte(n>>8), byte(n))
	case n <= math.MaxUint32:
		e.write(h32, byte(n>>24), byte(n>>16), byte(n>>8), byte(n))
	default:
		return ErrValueTooLarge
	}
	return nil
}

func (e *Encoder) encodeString(s string) error {
	n := len(s)
	switch {
	case n <= 0x1f:
		e.write(0xa0 | byte(n))
	case n <= math.MaxUint8:
		e.write(0xd9, byte(n))
	case n <= math.MaxUint16:
		e.write(0xda, byte(n>>8), byte(n))
	case n <= math.MaxUint32:
		e.write(0xdb, byte(n>>24), byte(n>>16), byte(n>>8), byte(n))
	default:
		return ErrValueTooLarge
	}
	e.buf = append(e.buf, s...)
	return nil
}

func (e *Encoder) encodeBinary(b []byte) error {
	n := len(b)
	switch {
	case n <= math.MaxUint8:
		e.write(0xc4, byte(n))
	case n <= math.MaxUint16:
		e.write(0xc5, byte(n>>8), byte(n))
	case n <= math.MaxUint32:
		e.write(0xc6, byte(n>>24), byte(n>>16), byte(n>>8), byte(n))
	default:
		return ErrValueTooLarge
	}
	e.buf = append(e.buf, b...)
	return nil
}

func (e *Encoder) encodeExt(typ int8, data []byte) error {
	n := len(data)
	switch n {
	case 1:
		e.write(0xd4)
	case 2:
		e.write(0xd5)
	case 4:
		e.write(0xd6)
	case 8:
		e.write(0xd7)
	case 16:
		e.write(0xd8)
	default:
		switch {
		case n <= math.MaxUint8:
			e.write(0xc7, byte(n))
		case n <= math.MaxUint16:
			e.write(0xc8, byte(n>>8), byte(n))
		case n <= math.MaxUint32:
			e.write(0xc9, byte(n>>24), byte(n>>16), byte(n>>8), byte(n))
		default:
			return ErrValueTooLarge
		}
	}
	e.write(byte(typ))
	e.buf = append(e.buf, data...)
	return nil
}

// encodeTimestamp 优先选择最紧凑的合法形态。
func encodeTimestamp(t time.Time) ([]byte, bool) {
	sec := t.Unix()
	nsec := int64(t.UnixNano()) - sec*1_000_000_000
	if nsec < 0 || nsec > 999_999_999 {
		return nil, false
	}
	usec := uint64(sec)
	if nsec == 0 && usec <= math.MaxUint32 {
		return []byte{
			byte(usec >> 24), byte(usec >> 16), byte(usec >> 8), byte(usec),
		}, true
	}
	if usec < 1<<34 {
		hi := uint64(nsec)<<2 | (usec >> 32)
		lo := usec & 0xffffffff
		return []byte{
			byte(hi >> 24), byte(hi >> 16), byte(hi >> 8), byte(hi),
			byte(lo >> 24), byte(lo >> 16), byte(lo >> 8), byte(lo),
		}, true
	}
	out := make([]byte, 12)
	ns := uint64(nsec)
	out[0] = byte(ns >> 24)
	out[1] = byte(ns >> 16)
	out[2] = byte(ns >> 8)
	out[3] = byte(ns)
	for i := 0; i < 8; i++ {
		out[4+i] = byte(usec >> (56 - 8*i))
	}
	return out, true
}
