package rdb

import (
	"encoding/binary"
	"fmt"
	"math"
	"strconv"
)

const sliceHeaderCost = 24

func malformed(format string, args ...any) error {
	return fmt.Errorf("%w: %s", ErrMalformedEncoding, fmt.Sprintf(format, args...))
}

func ziplistEntries(p []byte, budget *byteBudget) ([][]byte, error) {
	if len(p) < 11 {
		return nil, malformed("ziplist is only %d bytes", len(p))
	}
	if got := binary.LittleEndian.Uint32(p[0:4]); uint64(got) != uint64(len(p)) {
		return nil, malformed("ziplist header length %d, payload length %d", got, len(p))
	}
	zltail := binary.LittleEndian.Uint32(p[4:8])
	zllen := binary.LittleEndian.Uint16(p[8:10])

	pos := 10
	prevEntryLen := uint32(0)
	lastStart := uint32(10)
	vals := make([][]byte, 0, initialCap(uint64(zllen)))
	for {
		if pos >= len(p) {
			return nil, malformed("ziplist has no end marker")
		}
		if p[pos] == 0xff {
			if pos != len(p)-1 {
				return nil, malformed("ziplist has bytes after end marker")
			}
			break
		}
		start := pos
		prev, n, err := ziplistPrevLen(p[pos:])
		if err != nil {
			return nil, err
		}
		if prev != prevEntryLen {
			return nil, malformed("ziplist prevlen %d, previous entry length %d", prev, prevEntryLen)
		}
		pos += n
		if pos >= len(p) {
			return nil, malformed("ziplist entry has no encoding byte")
		}
		enc := p[pos]
		pos++
		var val []byte
		switch enc >> 6 {
		case 0:
			l := int(enc & 0x3f)
			if l > len(p)-pos {
				return nil, malformed("ziplist string overruns payload")
			}
			val = p[pos : pos+l]
			pos += l
		case 1:
			if pos >= len(p) {
				return nil, malformed("ziplist 14-bit string overruns payload")
			}
			l := int(enc&0x3f)<<8 | int(p[pos])
			pos++
			if l > len(p)-pos {
				return nil, malformed("ziplist string overruns payload")
			}
			val = p[pos : pos+l]
			pos += l
		case 2:
			if enc != 0x80 {
				return nil, malformed("ziplist reserved string encoding 0x%02x", enc)
			}
			if len(p)-pos < 4 {
				return nil, malformed("ziplist 32-bit string length overruns payload")
			}
			l := binary.BigEndian.Uint32(p[pos : pos+4])
			pos += 4
			if uint64(l) > uint64(len(p)-pos) {
				return nil, malformed("ziplist string overruns payload")
			}
			val = p[pos : pos+int(l)]
			pos += int(l)
		default:
			var iv int64
			var ok bool
			iv, n, ok = ziplistInteger(enc, p[pos:])
			if !ok {
				return nil, malformed("ziplist invalid integer encoding 0x%02x", enc)
			}
			pos += n
			var err error
			val, err = formatInt(iv, budget)
			if err != nil {
				return nil, err
			}
		}
		if len(vals) >= cap(vals) && len(vals) >= int(^uint(0)>>1) {
			return nil, malformed("ziplist entry count overflows")
		}
		if budget != nil {
			if err := budget.charge(sliceHeaderCost); err != nil {
				return nil, err
			}
		}
		vals = append(vals, val)
		prevEntryLen = uint32(pos - start)
		lastStart = uint32(start)
	}

	if zllen != 0xffff {
		if int(zllen) != len(vals) {
			return nil, malformed("ziplist header count %d, decoded %d", zllen, len(vals))
		}
	} else if len(vals) < 0xffff {
		return nil, malformed("ziplist header uses extended count for only %d entries", len(vals))
	}
	if zltail != lastStart {
		return nil, malformed("ziplist tail offset %d, last entry offset %d", zltail, lastStart)
	}
	return vals, nil
}

func ziplistPrevLen(p []byte) (uint32, int, error) {
	if len(p) == 0 {
		return 0, 0, malformed("ziplist prevlen missing")
	}
	if p[0] < 254 {
		return uint32(p[0]), 1, nil
	}
	if p[0] == 254 {
		if len(p) < 5 {
			return 0, 0, malformed("ziplist 32-bit prevlen overruns payload")
		}
		return binary.LittleEndian.Uint32(p[1:5]), 5, nil
	}
	return 0, 0, malformed("ziplist prevlen uses reserved byte 0xff")
}

func ziplistInteger(enc byte, p []byte) (int64, int, bool) {
	need := func(n int) bool { return len(p) >= n }
	switch enc {
	case 0xc0:
		if !need(2) {
			return 0, 0, false
		}
		return int64(int16(binary.LittleEndian.Uint16(p[:2]))), 2, true
	case 0xd0:
		if !need(4) {
			return 0, 0, false
		}
		return int64(int32(binary.LittleEndian.Uint32(p[:4]))), 4, true
	case 0xe0:
		if !need(8) {
			return 0, 0, false
		}
		return int64(binary.LittleEndian.Uint64(p[:8])), 8, true
	case 0xf0:
		if !need(3) {
			return 0, 0, false
		}
		v := int32(p[0]) | int32(p[1])<<8 | int32(p[2])<<16
		if v&0x800000 != 0 {
			v |= ^0xffffff
		}
		return int64(v), 3, true
	case 0xfe:
		if !need(1) {
			return 0, 0, false
		}
		return int64(int8(p[0])), 1, true
	default:
		if enc >= 0xf1 && enc <= 0xfd {
			return int64(enc&0x0f) - 1, 0, true
		}
	}
	return 0, 0, false
}

func listpackEntries(p []byte, budget *byteBudget) ([][]byte, error) {
	return listpackEntriesMode(p, budget, true)
}

func validateListpack(p []byte) error {
	_, err := listpackEntriesMode(p, nil, false)
	return err
}

func listpackEntriesMode(p []byte, budget *byteBudget, keep bool) ([][]byte, error) {
	if len(p) < 7 {
		return nil, malformed("listpack is only %d bytes", len(p))
	}
	if got := binary.LittleEndian.Uint32(p[0:4]); uint64(got) != uint64(len(p)) {
		return nil, malformed("listpack header length %d, payload length %d", got, len(p))
	}
	numElems := binary.LittleEndian.Uint16(p[4:6])
	pos := 6
	var vals [][]byte
	if keep {
		vals = make([][]byte, 0, initialCap(uint64(numElems)))
	}
	count := 0

	for {
		if pos >= len(p) {
			return nil, malformed("listpack has no end marker")
		}
		if p[pos] == 0xff {
			if pos != len(p)-1 {
				return nil, malformed("listpack has bytes after end marker")
			}
			break
		}
		start := pos
		enc := p[pos]
		pos++
		var val []byte
		var parseErr error

		switch {
		case enc&0x80 == 0:
			if keep {
				val, parseErr = formatInt(int64(enc), budget)
			}
		case enc&0xc0 == 0x80:
			l := int(enc & 0x3f)
			if l > len(p)-pos {
				return nil, malformed("listpack string overruns payload")
			}
			val = p[pos : pos+l]
			pos += l
		case enc&0xe0 == 0xc0:
			if pos >= len(p) {
				return nil, malformed("listpack 13-bit integer overruns payload")
			}
			v := int64(enc&0x1f)<<8 | int64(p[pos])
			pos++
			if v&0x1000 != 0 {
				v -= 0x2000
			}
			if keep {
				val, parseErr = formatInt(v, budget)
			}
		case enc&0xf0 == 0xe0:
			if pos >= len(p) {
				return nil, malformed("listpack 12-bit string overruns payload")
			}
			l := int(enc&0x0f)<<8 | int(p[pos])
			pos++
			if l > len(p)-pos {
				return nil, malformed("listpack string overruns payload")
			}
			val = p[pos : pos+l]
			pos += l
		default:
			switch enc {
			case 0xf0:
				if len(p)-pos < 4 {
					return nil, malformed("listpack 32-bit string length overruns payload")
				}
				l := binary.LittleEndian.Uint32(p[pos : pos+4])
				pos += 4
				if uint64(l) > uint64(len(p)-pos) {
					return nil, malformed("listpack string overruns payload")
				}
				val = p[pos : pos+int(l)]
				pos += int(l)
			case 0xf1:
				if len(p)-pos < 4 {
					return nil, malformed("listpack 32-bit integer overruns payload")
				}
				v := int64(int32(binary.LittleEndian.Uint32(p[pos : pos+4])))
				pos += 4
				if keep {
					val, parseErr = formatInt(v, budget)
				}
			case 0xf2:
				if len(p)-pos < 8 {
					return nil, malformed("listpack 64-bit integer overruns payload")
				}
				v := int64(binary.LittleEndian.Uint64(p[pos : pos+8]))
				pos += 8
				if keep {
					val, parseErr = formatInt(v, budget)
				}
			case 0xf3:
				if len(p)-pos < 2 {
					return nil, malformed("listpack 16-bit integer overruns payload")
				}
				v := int64(int16(binary.LittleEndian.Uint16(p[pos : pos+2])))
				pos += 2
				if keep {
					val, parseErr = formatInt(v, budget)
				}
			case 0xf4:
				if len(p)-pos < 3 {
					return nil, malformed("listpack 24-bit integer overruns payload")
				}
				v := int32(p[pos]) | int32(p[pos+1])<<8 | int32(p[pos+2])<<16
				if v&0x800000 != 0 {
					v |= ^0xffffff
				}
				pos += 3
				if keep {
					val, parseErr = formatInt(int64(v), budget)
				}
			case 0xf5:
				if len(p)-pos < 1 {
					return nil, malformed("listpack 8-bit integer overruns payload")
				}
				v := int64(int8(p[pos]))
				pos++
				if keep {
					val, parseErr = formatInt(v, budget)
				}
			default:
				return nil, malformed("listpack reserved encoding 0x%02x", enc)
			}
		}
		if parseErr != nil {
			return nil, parseErr
		}

		entryLen := uint64(pos - start)
		backLen, ok := listpackBacklenSize(entryLen)
		if !ok || backLen > len(p)-pos {
			return nil, malformed("listpack back-length overruns payload")
		}
		expected := encodeListpackBacklen(entryLen)
		if len(expected) != backLen {
			return nil, malformed("listpack back-length size mismatch")
		}
		for i := range expected {
			if p[pos+i] != expected[i] {
				return nil, malformed("listpack back-length mismatch")
			}
		}
		pos += backLen
		if keep && budget != nil {
			if err := budget.charge(sliceHeaderCost); err != nil {
				return nil, err
			}
		}
		if keep {
			vals = append(vals, val)
		}
		count++
	}

	if numElems != 0xffff {
		if int(numElems) != count {
			return nil, malformed("listpack header count %d, decoded %d", numElems, count)
		}
	} else if count < 0xffff {
		return nil, malformed("listpack header uses extended count for only %d entries", count)
	}
	return vals, nil
}

func listpackBacklenSize(l uint64) (int, bool) {
	switch {
	case l <= 127:
		return 1, true
	case l < 16383:
		return 2, true
	case l < 2097151:
		return 3, true
	case l < 268435455:
		return 4, true
	case l < (uint64(1) << 35):
		return 5, true
	default:
		return 0, false
	}
}

func encodeListpackBacklen(l uint64) []byte {
	switch {
	case l <= 127:
		return []byte{byte(l)}
	case l < 16383:
		return []byte{byte(l >> 7), byte(l&127) | 128}
	case l < 2097151:
		return []byte{byte(l >> 14), byte((l>>7)&127) | 128, byte(l&127) | 128}
	case l < 268435455:
		return []byte{byte(l >> 21), byte((l>>14)&127) | 128, byte((l>>7)&127) | 128, byte(l&127) | 128}
	default:
		return []byte{byte(l >> 28), byte((l>>21)&127) | 128, byte((l>>14)&127) | 128, byte((l>>7)&127) | 128, byte(l&127) | 128}
	}
}

func intsetEntries(p []byte, budget *byteBudget) ([][]byte, error) {
	if len(p) < 8 {
		return nil, malformed("intset is only %d bytes", len(p))
	}
	enc := binary.LittleEndian.Uint32(p[0:4])
	count := binary.LittleEndian.Uint32(p[4:8])
	if enc != 2 && enc != 4 && enc != 8 {
		return nil, malformed("intset has invalid element width %d", enc)
	}
	need := uint64(8) + uint64(enc)*uint64(count)
	if need != uint64(len(p)) {
		return nil, malformed("intset header needs %d bytes, payload is %d", need, len(p))
	}
	vals := make([][]byte, 0, initialCap(uint64(count)))
	var prev int64
	pos := 8
	for i := uint32(0); i < count; i++ {
		var v int64
		switch enc {
		case 2:
			v = int64(int16(binary.LittleEndian.Uint16(p[pos : pos+2])))
		case 4:
			v = int64(int32(binary.LittleEndian.Uint32(p[pos : pos+4])))
		case 8:
			v = int64(binary.LittleEndian.Uint64(p[pos : pos+8]))
		}
		if i > 0 && v <= prev {
			return nil, malformed("intset values are not strictly increasing")
		}
		prev = v
		pos += int(enc)
		b, err := formatInt(v, budget)
		if err != nil {
			return nil, err
		}
		if budget != nil {
			if err := budget.charge(sliceHeaderCost); err != nil {
				return nil, err
			}
		}
		vals = append(vals, b)
	}
	return vals, nil
}

func zipmapPairs(p []byte, budget *byteBudget) ([]FieldValue, error) {
	if len(p) < 2 {
		return nil, malformed("zipmap is only %d bytes", len(p))
	}
	declared := p[0]
	pos := 1
	var pairs []FieldValue
	for {
		if pos >= len(p) {
			return nil, malformed("zipmap has no end marker")
		}
		if p[pos] == 0xff {
			if pos != len(p)-1 {
				return nil, malformed("zipmap has bytes after end marker")
			}
			break
		}
		kl, n, err := zipmapLen(p[pos:])
		if err != nil {
			return nil, err
		}
		pos += n
		if kl > len(p)-pos {
			return nil, malformed("zipmap key overruns payload")
		}
		key := p[pos : pos+kl]
		pos += kl

		vl, n, err := zipmapLen(p[pos:])
		if err != nil {
			return nil, err
		}
		pos += n
		if pos >= len(p) {
			return nil, malformed("zipmap free-byte missing")
		}
		free := int(p[pos])
		pos++
		if vl > len(p)-pos || free > len(p)-pos-vl {
			return nil, malformed("zipmap value/free bytes overrun payload")
		}
		value := p[pos : pos+vl]
		pos += vl + free
		if budget != nil {
			if err := budget.charge(2 * sliceHeaderCost); err != nil {
				return nil, err
			}
		}
		pairs = append(pairs, FieldValue{Field: key, Value: value})
	}
	if declared < 254 {
		if int(declared) != len(pairs) {
			return nil, malformed("zipmap header count %d, decoded %d", declared, len(pairs))
		}
	} else if len(pairs) < 254 {
		return nil, malformed("zipmap header uses extended count for only %d entries", len(pairs))
	}
	return pairs, nil
}

func zipmapLen(p []byte) (int, int, error) {
	if len(p) == 0 {
		return 0, 0, malformed("zipmap length missing")
	}
	if p[0] < 254 {
		return int(p[0]), 1, nil
	}
	if p[0] == 254 {
		if len(p) < 5 {
			return 0, 0, malformed("zipmap 32-bit length overruns payload")
		}
		v := binary.LittleEndian.Uint32(p[1:5])
		if uint64(v) > uint64(math.MaxInt) {
			return 0, 0, malformed("zipmap length overflows int")
		}
		return int(v), 5, nil
	}
	return 0, 0, malformed("zipmap length uses reserved byte 0xff")
}

func parseScore(b []byte) (float64, error) {
	f, err := strconv.ParseFloat(string(b), 64)
	if err != nil || math.IsNaN(f) {
		return 0, malformed("invalid sorted-set score %q", b)
	}
	return f, nil
}
