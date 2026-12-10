package amqp

import (
	"fmt"
	"reflect"
)

func sprintf(format string, args ...any) string {
	return fmt.Sprintf(format, args...)
}

// valuesEqual compares AMQP values for map-key / descriptor equality.
func valuesEqual(a, b any) bool {
	if a == nil || b == nil {
		return a == b
	}
	if reflect.DeepEqual(a, b) {
		return true
	}
	// Fall back to comparable scalar families with different dynamic types
	// (for example Long vs longSmall decode both to Long, so they already
	// match; this branch only catches remaining pointer/value mismatches).
	va, vb := reflect.ValueOf(a), reflect.ValueOf(b)
	if va.Kind() == reflect.Pointer && vb.Kind() != reflect.Pointer {
		return false
	}
	if vb.Kind() == reflect.Pointer && va.Kind() != reflect.Pointer {
		return false
	}
	return false
}

// putUint writes big-endian unsigned integers.
func putUint(b []byte, v uint64, width int) {
	for i := width - 1; i >= 0; i-- {
		b[i] = byte(v)
		v >>= 8
	}
}

func uintBytes(v uint64) []byte {
	switch {
	case v == 0:
		return nil
	case v <= 0xff:
		return []byte{byte(v)}
	case v <= 0xffff:
		return []byte{byte(v >> 8), byte(v)}
	case v <= 0xffffffff:
		return []byte{byte(v >> 24), byte(v >> 16), byte(v >> 8), byte(v)}
	default:
		return []byte{
			byte(v >> 56), byte(v >> 48), byte(v >> 40), byte(v >> 32),
			byte(v >> 24), byte(v >> 16), byte(v >> 8), byte(v),
		}
	}
}

// resize grows dst and returns the newly appended segment of n bytes.
func grow(dst []byte, n int) ([]byte, []byte) {
	start := len(dst)
	dst = append(dst, make([]byte, n)...)
	return dst, dst[start:]
}

func appendUint(dst []byte, v uint64, width int) []byte {
	dst, seg := grow(dst, width)
	putUint(seg, v, width)
	return dst
}

// capAllocation caps a container preallocation count so that an attacker
// supplied element count can never force a multi-gigabyte slice.
func capAllocation(count, elementWidth, remaining int) int {
	if count < 0 || elementWidth <= 0 {
		return 0
	}
	limit := remaining/elementWidth + 1
	if limit < 0 || count <= limit {
		return count
	}
	return limit
}
