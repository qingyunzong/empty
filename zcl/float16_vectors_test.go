package zcl

import "testing"

func TestFloat16KnownVectors(t *testing.T) {
	cases := []struct {
		name string
		f32  float32
		bits uint16
	}{
		{"zero", 0, 0x0000},
		{"neg zero", negZero(), 0x8000},
		{"one", 1.0, 0x3c00},
		{"minus two", -2.0, 0xc000},
		{"one half", 0.5, 0x3800},
		{"smallest subnormal", 5.9604645e-8, 0x0001},
		{"largest subnormal", 6.097555e-5, 0x03ff},
		{"max normal", 65504.0, 0x7bff},
		{"infinity", posInf(), 0x7c00},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			got := f32tof16(c.f32)
			if got != c.bits {
				t.Fatalf("f32->f16 %v: got 0x%04x, want 0x%04x", c.f32, got, c.bits)
			}
			back := f16tof32(got)
			if c.name == "infinity" {
				if back != posInf() {
					t.Fatalf("infinity roundtrip: %v", back)
				}
				return
			}
			if back != c.f32 {
				t.Fatalf("f16->f32 0x%04x: got %v, want %v", got, back, c.f32)
			}
		})
	}
}

func TestFloat16OverflowSaturates(t *testing.T) {
	if got := f32tof16(70000.0); got != 0x7c00 {
		t.Fatalf("overflow: got 0x%04x, want +inf", got)
	}
	if got := f32tof16(-70000.0); got != 0xfc00 {
		t.Fatalf("neg overflow: got 0x%04x, want -inf", got)
	}
}

func posInf() float32 {
	var f float32 = 1.0
	return f / 0.0
}

func negZero() float32 {
	var f float32 = -1e-32
	f = f * 0.0
	return f
}
