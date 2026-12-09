package zcl

import "math"

// f16tof32 expands an IEEE 754 binary16 bit pattern into binary32.
func f16tof32(u uint16) float32 {
	const (
		signMask16 = 0x8000
		expMask16  = 0x7c00
		fracMask16 = 0x03ff
	)
	sign := uint32(u&signMask16) << 16
	exp := uint32(u&expMask16) >> 10
	frac := uint32(u & fracMask16)

	switch exp {
	case 0:
		if frac == 0 {
			return math.Float32frombits(sign)
		}
		// Subnormal: normalize into the binary32 exponent range.
		for frac&0x0400 == 0 {
			frac <<= 1
			exp--
		}
		exp++
		frac &= 0x03ff
		return math.Float32frombits(sign | ((exp + (127 - 15)) << 23) | (frac << 13))
	case 0x1f:
		// Infinity or NaN; preserve the payload and signalling status.
		return math.Float32frombits(sign | 0x7f800000 | (frac << 13))
	default:
		return math.Float32frombits(sign | ((exp + (127 - 15)) << 23) | (frac << 13))
	}
}

// f32tof16 rounds a binary32 value to the nearest binary16 bit pattern.
func f32tof16(f float32) uint16 {
	u := math.Float32bits(f)
	const (
		signMask32 = 0x80000000
		expMask32  = 0x7f800000
		fracMask32 = 0x007fffff
		inf16      = 0x7c00
	)
	sign := uint16((u & signMask32) >> 16)
	exp := int((u & expMask32) >> 23)
	frac := u & fracMask32

	switch exp {
	case 0xff: // NaN / infinity
		if frac == 0 {
			return sign | inf16
		}
		// Collapse the NaN payload into 10 bits while keeping it a NaN.
		payload := (frac >> 13) | 1
		return sign | inf16 | uint16(payload&0x3ff)
	case 0: // subnormal or signed zero
		return sign
	}

	// Re-bias the exponent from 8 bits to 5 bits.
	biased := exp - 127 + 15
	if biased >= 0x1f {
		return sign | inf16 // overflow saturates to infinity
	}
	if biased <= 0 {
		// Subnormal output (or rounding into zero).
		shift := uint(14 - biased)
		whole := (frac | 0x00800000) >> shift
		round := uint32(1) << (shift - 1)
		rest := (frac | 0x00800000) & (round - 1)
		v := whole
		if rest > round || (rest == round && (whole&1) == 1) {
			v++
		}
		return sign | uint16(v)
	}

	// Normal output with round-to-nearest-even on the 13 dropped bits.
	v := (uint16(biased) << 10) | uint16(frac>>13)
	rest := frac & 0xfff
	if rest > 0x800 || (rest == 0x800 && (v&1) == 1) {
		v++
	}
	return sign | v
}
