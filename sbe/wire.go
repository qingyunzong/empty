package sbe

import (
	"encoding/binary"
	"math"
)

// HeaderSize is the fixed FIX SBE message header size: four little-endian
// uint16 values.
const HeaderSize = 8

// DefaultMaxDepth is the compiled schema nesting safety limit. A trusted
// schema may contain at most this many nested repeating-group levels.
const DefaultMaxDepth = 64

// DefaultMaxGroupCount is a streaming-only fail-fast cap. Slice verification
// additionally proves that every claimed entry fits the supplied bytes.
const DefaultMaxGroupCount uint64 = 1 << 24

func putUint16(dst []byte, value uint16) { binary.LittleEndian.PutUint16(dst, value) }

func putUint32(dst []byte, value uint32) { binary.LittleEndian.PutUint32(dst, value) }

func putUint64(dst []byte, value uint64) { binary.LittleEndian.PutUint64(dst, value) }

func readUint16(src []byte) uint16 { return binary.LittleEndian.Uint16(src) }

func readUint32(src []byte) uint32 { return binary.LittleEndian.Uint32(src) }

func readUint64(src []byte) uint64 { return binary.LittleEndian.Uint64(src) }

func readWidth(width CountWidth, src []byte) (uint64, error) {
	if !width.valid() || len(src) < int(width) {
		return 0, violation(ErrHeader, CodeHeader, 0, "invalid width %d or short prefix", width)
	}
	switch width {
	case Width8:
		return uint64(src[0]), nil
	case Width16:
		return uint64(readUint16(src)), nil
	case Width32:
		return uint64(readUint32(src)), nil
	default:
		return 0, violation(ErrHeader, CodeHeader, 0, "unsupported prefix width %d", width)
	}
}

func putWidth(width CountWidth, dst []byte, value uint64) error {
	if !width.valid() || len(dst) < int(width) {
		return violation(ErrInvalidArgument, CodeHeader, 0, "cannot encode width %d into %d bytes", width, len(dst))
	}
	max := width.max()
	if value > max {
		return violation(ErrOverflow, CodeOverflow, 0, "value %d does not fit width %d (max %d)", value, width, max)
	}
	switch width {
	case Width8:
		dst[0] = byte(value)
	case Width16:
		putUint16(dst, uint16(value))
	case Width32:
		putUint32(dst, uint32(value))
	}
	return nil
}

func addInt(a, b int) (int, bool) {
	if b > 0 && a > math.MaxInt-b {
		return 0, false
	}
	if b < 0 && a < math.MinInt-b {
		return 0, false
	}
	return a + b, true
}

func addUint64(a, b uint64) (uint64, bool) {
	if a > math.MaxUint64-b {
		return 0, false
	}
	return a + b, true
}

func mulUint64(a, b uint64) (uint64, bool) {
	if a != 0 && b > math.MaxUint64/a {
		return 0, false
	}
	return a * b, true
}

func uint64ToInt(value uint64) (int, bool) {
	if value > math.MaxInt {
		return 0, false
	}
	return int(value), true
}
