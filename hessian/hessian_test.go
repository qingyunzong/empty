package hessian

import (
	"bytes"
	"math"
	"testing"
	"time"
)

func roundTrip(t *testing.T, v any) any {
	t.Helper()
	data, err := Marshal(v)
	if err != nil {
		t.Fatalf("marshal %#v: %v", v, err)
	}
	out, err := Unmarshal(data)
	if err != nil {
		t.Fatalf("unmarshal %#v (% x): %v", v, data, err)
	}
	return out
}

func TestPrimitives(t *testing.T) {
	if got := roundTrip(t, nil); got != nil {
		t.Fatalf("nil: got %v", got)
	}
	if got := roundTrip(t, true); got != true {
		t.Fatalf("true: %v", got)
	}
	if got := roundTrip(t, false); got != false {
		t.Fatalf("false: %v", got)
	}

	ints := []int64{0, 1, -1, 47, -16, 48, -17, 2047, -2048, 2048,
		262143, -262144, 262144, math.MaxInt32, math.MinInt32,
		math.MaxInt32 + 1, math.MinInt32 - 1, math.MaxInt64, math.MinInt64}
	for _, v := range ints {
		got := roundTrip(t, v)
		if num(got) != float64(v) {
			t.Fatalf("int %d: got %v (%T)", v, got, got)
		}
	}

	uints := []uint64{0, 1, 47, 2048, math.MaxInt32, math.MaxInt64}
	for _, v := range uints {
		got := roundTrip(t, v)
		if num(got) != float64(v) {
			t.Fatalf("uint %d: got %v", v, got)
		}
	}

	doubles := []float64{0, 1, -1, 127, -128, 32767, -32768,
		1.5, 3.14159, float64(float32(2.5)), 1e300, -1e-300, 0.1}
	for _, v := range doubles {
		got := roundTrip(t, v)
		if got != v {
			t.Fatalf("double %v: got %v", v, got)
		}
	}
}

func TestStringAndBinary(t *testing.T) {
	strs := []string{
		"", "a", "hello",
		string(make([]rune, 40)),
		string(make([]rune, 2000)),
		string(make([]rune, 70000)),
		"héllo 世界 🚀",
	}
	big := make([]rune, 70000)
	for i := range big {
		big[i] = rune('a' + i%26)
	}
	strs[3] = string(make([]rune, 40))
	strs[4] = string(make([]rune, 2000))
	strs[5] = string(big)
	for _, v := range strs {
		got := roundTrip(t, v)
		if got != v {
			t.Fatalf("string len %d mismatch", len(v))
		}
	}

	bins := [][]byte{{}, {1}, bytes.Repeat([]byte{0xab}, 20),
		bytes.Repeat([]byte{7}, 2000), bytes.Repeat([]byte{9}, 70000)}
	for _, v := range bins {
		got := roundTrip(t, v)
		if !bytes.Equal(got.([]byte), v) {
			t.Fatalf("binary len %d mismatch", len(v))
		}
	}
}

func TestDates(t *testing.T) {
	cases := []time.Time{
		time.UnixMilli(0).UTC(),
		time.UnixMilli(60000 * 12345).UTC(),
		time.UnixMilli(1700000000123).UTC(),
	}
	for _, v := range cases {
		got := roundTrip(t, v)
		if !got.(time.Time).Equal(v) {
			t.Fatalf("date %v: got %v", v, got)
		}
	}
}

func num(v any) float64 {
	switch x := v.(type) {
	case int32:
		return float64(x)
	case int64:
		return float64(x)
	default:
		return math.NaN()
	}
}
