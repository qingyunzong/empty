package sshwire

import (
	"bytes"
	"errors"
	"math/big"
	"testing"
)

func TestCursorPrimitives(t *testing.T) {
	var buf []byte
	buf = AppendByte(buf, 7)
	buf = AppendBool(buf, true)
	buf = AppendUint32(buf, 0x01020304)
	buf = AppendUint64(buf, 0x0102030405060708)
	buf = AppendString(buf, []byte("hello"))
	c := NewCursor(buf)
	if c.Byte() != 7 || !c.Bool() || c.Uint32() != 0x01020304 ||
		c.Uint64() != 0x0102030405060708 || string(c.String()) != "hello" {
		t.Fatal("primitive mismatch")
	}
	if err := c.Close(); err != nil {
		t.Fatal(err)
	}

	short := []byte{0, 0, 0, 5, 'a'}
	if err := NewCursor(short).Err(); err != nil {
		t.Fatal(err)
	}
	c2 := NewCursor(short)
	_ = c2.String()
	if !errors.Is(c2.Err(), ErrTruncated) {
		t.Fatalf("want truncated, got %v", c2.Err())
	}
}

func TestCursorTrailingBytes(t *testing.T) {
	c := NewCursor([]byte{1, 2, 3})
	_ = c.Byte()
	if err := c.Close(); err == nil {
		t.Fatal("strict cursor must reject trailing bytes")
	}
	l := NewCursor([]byte{1, 2, 3}).Lenient()
	_ = l.Byte()
	if err := l.Close(); err != nil {
		t.Fatalf("lenient must ignore trailing: %v", err)
	}
}

func TestMPIntRoundTrip(t *testing.T) {
	cases := []struct {
		v   *big.Int
		hex string
	}{
		{big.NewInt(0), "00000000"},
		{big.NewInt(1), "0000000101"},
		{big.NewInt(127), "000000017f"},
		{big.NewInt(128), "000000020080"},
		{big.NewInt(-1), "00000001ff"},
		{big.NewInt(-128), "0000000180"},
		{big.NewInt(-129), "00000002ff7f"},
		{new(big.Int).SetBytes(bytes.Repeat([]byte{0xab}, 4)), ""},
	}
	for _, tc := range cases {
		enc := AppendBigMPInt(nil, tc.v)
		if tc.hex != "" && toHex(enc) != tc.hex {
			t.Fatalf("%v: got %s want %s", tc.v, toHex(enc), tc.hex)
		}
		got := NewCursor(enc).BigMPInt()
		if got.Cmp(tc.v) != 0 {
			t.Fatalf("roundtrip %v -> %v", tc.v, got)
		}
		mag, neg, err := NewCursor(enc).MPInt()
		if err != nil {
			t.Fatalf("mpint mag: %v", err)
		}
		wantNeg := tc.v.Sign() < 0
		if neg != wantNeg {
			t.Fatalf("sign %v", tc.v)
		}
		if tc.v.Sign() != 0 {
			wantMag := tc.v.Bytes()
			if !bytes.Equal(mag, wantMag) {
				t.Fatalf("mag %x want %x", mag, wantMag)
			}
		} else if mag != nil {
			t.Fatal("zero must be nil mag")
		}
	}
}

func TestMPIntMalformed(t *testing.T) {
	bad := [][]byte{
		{0, 0, 0, 2, 0x00, 0x01}, // superfluous leading zero
		{0, 0, 0, 2, 0x00, 0x7f}, // superfluous leading zero
		{0, 0, 0, 2, 0xff, 0x80}, // superfluous 0xff
		{0, 0, 0, 2, 0xff, 0xff}, // superfluous 0xff
		{0, 0, 0, 1, 0x00},       // single zero byte is non-canonical too
	}
	for _, b := range bad {
		c := NewCursor(b)
		_ = c.BigMPInt()
		if !errors.Is(c.Err(), ErrMalformedMPInt) {
			t.Fatalf("%x: want malformed, got %v", b, c.Err())
		}
		c2 := NewCursor(b)
		_, _, err := c2.MPInt()
		if !errors.Is(err, ErrMalformedMPInt) {
			t.Fatalf("%x: mag want malformed, got %v", b, err)
		}
	}
	// Lenient cursor still bounds-checks but skips canonical checks.
	l := NewCursor(append([]byte{0, 0, 0, 2}, 0x00, 0x01)).Lenient()
	if v := l.BigMPInt(); v == nil || v.Int64() != 1 {
		t.Fatalf("lenient parse: %v", v)
	}
}

func TestNameList(t *testing.T) {
	enc := AppendString(nil, []byte("aes128-ctr,aes256-ctr,umac-64"))
	got := NewCursor(enc).NameList()
	want := []string{"aes128-ctr", "aes256-ctr", "umac-64"}
	if len(got) != len(want) {
		t.Fatalf("count %d", len(got))
	}
	for i := range want {
		if string(got[i]) != want[i] {
			t.Fatalf("%d: %s", i, got[i])
		}
	}
	bad := [][]byte{
		AppendString(nil, []byte("a,,b")),
		AppendString(nil, []byte(",a")),
		AppendString(nil, []byte("a,")),
		AppendString(nil, []byte("a b")),
	}
	for _, b := range bad {
		c := NewCursor(b)
		_ = c.NameList()
		if !errors.Is(c.Err(), ErrMalformedNameList) {
			t.Fatalf("%x: %v", b, c.Err())
		}
	}
	empty := AppendString(nil, nil)
	if toks := NewCursor(empty).NameList(); toks != nil {
		t.Fatal("empty name-list must decode to nil")
	}
}

func toHex(b []byte) string {
	const digits = "0123456789abcdef"
	out := make([]byte, len(b)*2)
	for i, x := range b {
		out[2*i] = digits[x>>4]
		out[2*i+1] = digits[x&0xf]
	}
	return string(out)
}
