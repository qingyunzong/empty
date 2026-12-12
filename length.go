package rdb

import (
	"encoding/binary"
	"fmt"
	"io"
	"math"
	"strconv"
)

type byteBudget struct {
	max  int
	used int
}

func (b *byteBudget) charge(n int) error {
	if n < 0 || b.used > b.max-n {
		return fmt.Errorf("%w: object needs more than %d bytes", ErrLimit, b.max)
	}
	b.used += n
	return nil
}

// readLength decodes the variable-length integer used throughout RDB. The
// returned special flag means the top bits were 11 and code identifies the
// string encoding (0=int8, 1=int16, 2=int32, 3=LZF).
func (d *Decoder) readLength(op string) (value uint64, special bool, code byte, err error) {
	first, err := d.r.readByte()
	if err != nil {
		if err == io.EOF {
			return 0, false, 0, ErrTruncated
		}
		return 0, false, 0, err
	}
	switch first >> 6 {
	case 0:
		return uint64(first & 0x3f), false, 0, nil
	case 1:
		second, err := d.r.readByte()
		if err != nil {
			return 0, false, 0, truncated(err)
		}
		return uint64(first&0x3f)<<8 | uint64(second), false, 0, nil
	case 2:
		switch first {
		case 0x80:
			var p [4]byte
			if err := d.r.readFull(p[:]); err != nil {
				return 0, false, 0, truncated(err)
			}
			return uint64(binary.BigEndian.Uint32(p[:])), false, 0, nil
		case 0x81:
			var p [8]byte
			if err := d.r.readFull(p[:]); err != nil {
				return 0, false, 0, truncated(err)
			}
			return binary.BigEndian.Uint64(p[:]), false, 0, nil
		default:
			return 0, false, 0, fmt.Errorf("%w: reserved length prefix 0x%02x", ErrMalformedLength, first)
		}
	default:
		code = first & 0x3f
		if code > 3 {
			return 0, false, 0, fmt.Errorf("%w: reserved string encoding %d", ErrMalformedLength, code)
		}
		return 0, true, code, nil
	}
}

func (d *Decoder) readPlainLength(op string, max uint64) (uint64, error) {
	v, special, _, err := d.readLength(op)
	if err != nil {
		return 0, err
	}
	if special {
		return 0, fmt.Errorf("%w: encoded string used where a length was required", ErrMalformedLength)
	}
	if max > 0 && v > max {
		return 0, fmt.Errorf("%w: length %d exceeds limit %d", ErrLengthOutOfRange, v, max)
	}
	return v, nil
}

func (d *Decoder) readCount(op string, minBytes uint64) (uint64, error) {
	n, err := d.readPlainLength(op, math.MaxUint64)
	if err != nil {
		return 0, err
	}
	if n > d.cfg.maxCollectionLen {
		return 0, fmt.Errorf("%w: collection has %d entries, limit is %d", ErrLimit, n, d.cfg.maxCollectionLen)
	}
	if minBytes > 0 {
		if rem, ok := d.r.remaining(); ok && rem >= 0 {
			if n > uint64(rem)/minBytes {
				return 0, fmt.Errorf("%w: declared %d entries, only %d bytes remain", ErrLengthOutOfRange, n, rem)
			}
		}
	}
	return n, nil
}

// readString returns a newly allocated binary-safe string. integer reports
// Redis's compact integer encoding, and intValue is only meaningful when it is
// true.
func (d *Decoder) readString(op string, maxBytes int, budget *byteBudget) (data []byte, integer bool, intValue int64, err error) {
	v, special, code, err := d.readLength(op)
	if err != nil {
		return nil, false, 0, err
	}
	if !special {
		if rem, ok := d.r.remaining(); ok && rem >= 0 && v > uint64(rem) {
			return nil, false, 0, fmt.Errorf("%w: declared string length %d, only %d bytes remain", ErrTruncated, v, rem)
		}
		if v > math.MaxInt {
			return nil, false, 0, fmt.Errorf("%w: string length %d overflows int", ErrLengthOutOfRange, v)
		}
		n := int(v)
		if maxBytes > 0 && n > maxBytes {
			return nil, false, 0, fmt.Errorf("%w: string length %d exceeds limit %d", ErrLimit, n, maxBytes)
		}
		if budget != nil {
			if err := budget.charge(n); err != nil {
				return nil, false, 0, err
			}
		}
		buf := make([]byte, n)
		if err := d.r.readFull(buf); err != nil {
			return nil, false, 0, err
		}
		return buf, false, 0, nil
	}

	switch code {
	case 0:
		var p [1]byte
		if err := d.r.readFull(p[:]); err != nil {
			return nil, false, 0, err
		}
		iv := int64(int8(p[0]))
		b, err := formatInt(iv, budget)
		return b, true, iv, err
	case 1:
		var p [2]byte
		if err := d.r.readFull(p[:]); err != nil {
			return nil, false, 0, err
		}
		iv := int64(int16(binary.LittleEndian.Uint16(p[:])))
		b, err := formatInt(iv, budget)
		return b, true, iv, err
	case 2:
		var p [4]byte
		if err := d.r.readFull(p[:]); err != nil {
			return nil, false, 0, err
		}
		iv := int64(int32(binary.LittleEndian.Uint32(p[:])))
		b, err := formatInt(iv, budget)
		return b, true, iv, err
	case 3:
		compLen, err := d.readPlainLength(op+"/lzf-compressed", uint64(maxBytes))
		if err != nil {
			return nil, false, 0, err
		}
		outLen, err := d.readPlainLength(op+"/lzf-uncompressed", uint64(maxBytes))
		if err != nil {
			return nil, false, 0, err
		}
		if outLen > math.MaxInt {
			return nil, false, 0, fmt.Errorf("%w: LZF output length overflows int", ErrLengthOutOfRange)
		}
		if rem, ok := d.r.remaining(); ok && int64(compLen) > rem {
			return nil, false, 0, fmt.Errorf("%w: compressed string length %d, only %d bytes remain", ErrTruncated, compLen, rem)
		}
		if budget != nil {
			if err := budget.charge(int(outLen)); err != nil {
				return nil, false, 0, err
			}
		}
		comp := make([]byte, int(compLen))
		if err := d.r.readFull(comp); err != nil {
			return nil, false, 0, err
		}
		out, derr := lzfDecompress(comp, int(outLen))
		if derr != nil {
			return nil, false, 0, derr
		}
		return out, false, 0, nil
	default:
		return nil, false, 0, fmt.Errorf("%w: unknown string encoding %d", ErrMalformedLength, code)
	}
}

func formatInt(v int64, budget *byteBudget) ([]byte, error) {
	var tmp [20]byte
	b := strconv.AppendInt(tmp[:0], v, 10)
	if budget != nil {
		if err := budget.charge(len(b)); err != nil {
			return nil, err
		}
	}
	out := make([]byte, len(b))
	copy(out, b)
	return out, nil
}

func truncated(err error) error {
	if err == io.EOF || err == ErrTruncated {
		return ErrTruncated
	}
	return err
}
