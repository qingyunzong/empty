package amqp

import (
	"bytes"
	"math"
	"testing"
	"time"
)

func roundTrip(t *testing.T, v any) any {
	t.Helper()
	raw, err := MarshalValue(v)
	if err != nil {
		t.Fatalf("marshal %T: %v", v, err)
	}
	got, n, err := Decode(raw)
	if err != nil {
		t.Fatalf("decode %T (% x): %v", v, raw, err)
	}
	if n != len(raw) {
		t.Fatalf("%T: consumed %d of %d bytes", v, n, len(raw))
	}
	return got
}

func TestScalarRoundTrip(t *testing.T) {
	cases := []any{
		nil, true, false,
		UByte(200), Byte(-7),
		UShort(60000), Short(-30000),
		UInt(0), UInt(7), UInt(70000),
		Int(-40000), Int(40000),
		ULong(0), ULong(9), ULong(math.MaxUint64),
		Long(-1), Long(1 << 40),
		Float(3.14), Double(2.718281828),
		Char('中'),
		Symbol("amqp:example"),
		"hello, 世界",
		Binary{0, 1, 2, 250},
		Decimal32(123), Decimal64(456), Decimal128{1, 2, 3},
		UUID{0x6b, 0xa7, 0xb8, 0x10, 0x9d, 0xad, 0x11, 0xd1, 0x80, 0xb4, 0, 0xc0, 0x4f, 0xd4, 0x30, 0xc8},
		Timestamp(time.Date(2026, 12, 11, 8, 0, 0, 0, time.UTC)),
	}
	for _, v := range cases {
		got := roundTrip(t, v)
		if !valuesEqual(got, v) {
			t.Fatalf("round trip mismatch for %T: got %#v want %#v", v, got, v)
		}
	}
}

func TestLargeVariableEncodings(t *testing.T) {
	big := make(Binary, 300)
	for i := range big {
		big[i] = byte(i)
	}
	got := roundTrip(t, big).(Binary)
	if !bytes.Equal(got, big) {
		t.Fatal("large binary mismatch")
	}
	longStr := string(bytes.Repeat([]byte("a"), 300))
	if got := roundTrip(t, longStr); got != longStr {
		t.Fatal("large string mismatch")
	}
	longSym := Symbol(string(bytes.Repeat([]byte("s"), 300)))
	if got := roundTrip(t, longSym); got != longSym {
		t.Fatal("large symbol mismatch")
	}
}

func TestListRoundTrip(t *testing.T) {
	list := List{Int(1), "two", ULong(3), nil, BoolTrue()}
	raw, err := MarshalValue(list)
	if err != nil {
		t.Fatal(err)
	}
	got, n, err := Decode(raw)
	if err != nil {
		t.Fatal(err)
	}
	if n != len(raw) {
		t.Fatalf("consumed %d of %d", n, len(raw))
	}
	gl := got.(List)
	if len(gl) != len(list) {
		t.Fatalf("list len %d want %d", len(gl), len(list))
	}
	for i := range list {
		if !valuesEqual(gl[i], list[i]) {
			t.Fatalf("list[%d] = %#v want %#v", i, gl[i], list[i])
		}
	}
}

func TestEmptyContainers(t *testing.T) {
	raw, _ := MarshalValue(List{})
	if raw[0] != codeList0 {
		t.Fatalf("empty list code = %x", raw[0])
	}
	if _, _, err := Decode(raw); err != nil {
		t.Fatal(err)
	}

	raw, _ = MarshalValue(Map{})
	if _, _, err := Decode(raw); err != nil {
		t.Fatal(err)
	}
}

func TestMapStrictness(t *testing.T) {
	m, err := NewMap(Symbol("a"), Int(1), "b", Long(2))
	if err != nil {
		t.Fatal(err)
	}
	raw, err := MarshalValue(m)
	if err != nil {
		t.Fatal(err)
	}
	got, _, err := Decode(raw)
	if err != nil {
		t.Fatal(err)
	}
	gm := got.(Map)
	if v, ok := gm.Lookup(Symbol("a")); !ok || v != Int(1) {
		t.Fatalf("map lookup a = %#v", v)
	}

	if _, err := NewMap("k", 1, "k", 2); err == nil {
		t.Fatal("expected duplicate key error")
	}

	// Wire-level duplicate: build a map32 with two identical keys by hand.
	dup := []byte{
		codeMap32,
		0, 0, 0, 13, // size = 13
		0, 0, 0, 4, // count = 4 (2 pairs)
		codeStr8, 1, 'k', codeIntSmall, 1,
		codeStr8, 1, 'k', codeIntSmall, 2,
	}
	if _, _, err := Decode(dup); err == nil {
		t.Fatal("decoder accepted duplicate map keys")
	}

	// Odd element count.
	odd := []byte{codeMap8, 4, 3, codeStr8, 1, 'k', codeNull}
	if _, _, err := Decode(odd); err == nil {
		t.Fatal("decoder accepted odd map count")
	}
}

func TestArrayHomogeneity(t *testing.T) {
	arr := MustArray(Int(1), Int(2), Int(3))
	raw, err := MarshalValue(arr)
	if err != nil {
		t.Fatal(err)
	}
	got, _, err := Decode(raw)
	if err != nil {
		t.Fatal(err)
	}
	ga := got.(*Array)
	if len(ga.Elements) != 3 || ga.Elements[1] != Int(2) {
		t.Fatalf("array decode = %#v", ga)
	}

	if _, err := NewArray(Int(1), Long(2)); err == nil {
		t.Fatal("accepted heterogeneous array")
	}

	// Variable-width element array.
	strArr := MustArray(Symbol("a"), Symbol("bb"), Symbol("ccc"))
	raw, err = MarshalValue(strArr)
	if err != nil {
		t.Fatal(err)
	}
	got, _, err = Decode(raw)
	if err != nil {
		t.Fatal(err)
	}
	if els := got.(*Array).Elements; len(els) != 3 || els[2] != Symbol("ccc") {
		t.Fatalf("symbol array = %#v", els)
	}

	// Described array: homogeneous accepted descriptors.
	d1 := &Described{Descriptor: ULong(DescAccepted), Value: List{}}
	d2 := &Described{Descriptor: ULong(DescAccepted), Value: List{}}
	darr, err := NewArray(d1, d2)
	if err != nil {
		t.Fatal(err)
	}
	raw, err = MarshalValue(darr)
	if err != nil {
		t.Fatal(err)
	}
	got, _, err = Decode(raw)
	if err != nil {
		t.Fatal(err)
	}
	da := got.(*Array)
	if len(da.Elements) != 2 {
		t.Fatalf("described array len = %d", len(da.Elements))
	}
}

func TestDescribedUnknownFallback(t *testing.T) {
	d := &Described{Descriptor: Symbol("x:custom"), Value: List{Int(1)}}
	raw, err := MarshalValue(d)
	if err != nil {
		t.Fatal(err)
	}
	got, _, err := Decode(raw)
	if err != nil {
		t.Fatal(err)
	}
	gd, ok := got.(*Described)
	if !ok || gd.Descriptor != Symbol("x:custom") {
		t.Fatalf("unknown descriptor fallback = %#v", got)
	}
}

func TestInvalidUTF8(t *testing.T) {
	raw := []byte{codeStr8, 2, 0xff, 0xfe}
	if _, _, err := Decode(raw); err == nil {
		t.Fatal("accepted invalid UTF-8")
	}
}

// BoolTrue is a small helper used in list tests.
func BoolTrue() bool { return true }
