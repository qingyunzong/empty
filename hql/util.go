package hql

import (
	"math"
	"strconv"
)

func mathFloat(bits uint64) float64 { return math.Float64frombits(bits) }

func mathBits(f float64) uint64 { return math.Float64bits(f) }

func itoa(n uint64) string { return strconv.FormatUint(n, 10) }

func clampFloat(v, lo, hi float64) float64 {
	if v < lo {
		return lo
	}
	if v > hi {
		return hi
	}
	return v
}
