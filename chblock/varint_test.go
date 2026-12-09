package chblock_test

import (
	"bytes"
	"errors"
	"testing"

	ch "prescreen.local/ps-ae45395211/chblock"
)

func TestDecodeVarUIntBoundaries(t *testing.T) {
	cases := []struct {
		name string
		in   []byte
		want uint64
		n    int
	}{
		{name: "zero", in: []byte{0x00}, want: 0, n: 1},
		{name: "one", in: []byte{0x01}, want: 1, n: 1},
		{name: "max single", in: []byte{0x7f}, want: 127, n: 1},
		{name: "128", in: []byte{0x80, 0x01}, want: 128, n: 2},
		{name: "max uint64", in: []byte{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01}, want: ^uint64(0), n: 10},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			got, n, err := ch.DecodeVarUInt(tc.in)
			if err != nil {
				t.Fatalf("DecodeVarUInt error: %v", err)
			}
			if got != tc.want || n != tc.n {
				t.Fatalf("got value=%d n=%d, want value=%d n=%d", got, n, tc.want, tc.n)
			}
			encoded := ch.AppendVarUInt(nil, tc.want)
			if !bytes.Equal(encoded, tc.in[:tc.n]) {
				t.Fatalf("AppendVarUInt round trip encoding %x != %x", encoded, tc.in[:tc.n])
			}
		})
	}
}

func TestDecodeVarUIntRejectsOverTenAndShiftOverflow(t *testing.T) {
	t.Run("eleven continuation bytes", func(t *testing.T) {
		in := bytes.Repeat([]byte{0xff}, 11)
		_, _, err := ch.DecodeVarUInt(in)
		if !errors.Is(err, ch.ErrVarUIntTooLong) {
			t.Fatalf("expected ErrVarUIntTooLong, got %v", err)
		}
	})
	t.Run("tenth payload shifts beyond uint64", func(t *testing.T) {
		in := append(bytes.Repeat([]byte{0xff}, 9), 0x02)
		_, _, err := ch.DecodeVarUInt(in)
		if !errors.Is(err, ch.ErrVarUIntOverflow) {
			t.Fatalf("expected ErrVarUIntOverflow, got %v", err)
		}
	})
	t.Run("truncated continuation", func(t *testing.T) {
		_, _, err := ch.DecodeVarUInt([]byte{0x80})
		if err == nil {
			t.Fatal("expected truncated VarUInt error")
		}
	})
}

func TestNativeRejectsIllegalHeaderVarUIntUnderOneByteFeed(t *testing.T) {
	for _, tc := range []struct {
		name string
		head []byte
		code ch.Code
	}{
		{name: "over ten", head: bytes.Repeat([]byte{0xff}, 11), code: ch.CodeVarUIntTooLong},
		{name: "shift overflow", head: append(bytes.Repeat([]byte{0xff}, 9), 0x02), code: ch.CodeVarUIntOverflow},
	} {
		t.Run(tc.name, func(t *testing.T) {
			data := append(append([]byte{}, tc.head...), 0x00, 0x00)
			_, err := ch.DecodeNative(bytes.NewReader(data))
			expectCode(t, err, tc.code)

			_, err = ch.DecodeNative(&ch.OneByteReader{R: bytes.NewReader(data)})
			expectCode(t, err, tc.code)
		})
	}
}

func TestStrictCanonicalVarUIntRejectsNonMinimal(t *testing.T) {
	data := []byte{0x80, 0x00} // column count zero is followed by truncated block, but canonical check happens first.
	_, err := ch.DecodeNative(bytes.NewReader(data), ch.WithStrictCanonicalVarUInt())
	expectCode(t, err, ch.CodeVarUInt)
}
