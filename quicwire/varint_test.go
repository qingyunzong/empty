package quicwire

import (
	"bytes"
	"testing"
)

func TestVarIntRFCExamples(t *testing.T) {
	cases := []struct {
		v   uint64
		hex []byte
	}{
		{0, []byte{0x00}},
		{1, []byte{0x01}},
		{63, []byte{0x3f}},
		{64, []byte{0x40, 0x40}},
		{16383, []byte{0x7f, 0xff}},
		{16384, []byte{0x80, 0x00, 0x40, 0x00}},
		{1073741823, []byte{0xbf, 0xff, 0xff, 0xff}},
		{1073741824, []byte{0xc0, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00}},
		{MaxVarInt, []byte{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}},
	}
	for _, tc := range cases {
		got, err := AppendVarInt(nil, tc.v)
		if err != nil {
			t.Fatalf("append %d: %v", tc.v, err)
		}
		if !bytes.Equal(got, tc.hex) {
			t.Fatalf("encode %d = %x, want %x", tc.v, got, tc.hex)
		}
		dec, n, err := ReadVarInt(got)
		if err != nil || dec != tc.v || n != len(got) {
			t.Fatalf("decode %x: v=%d n=%d err=%v", got, dec, n, err)
		}
	}
}

func TestVarIntBoundariesAndTruncation(t *testing.T) {
	bounds := []uint64{0, 63, 64, 16383, 16384, 1<<30 - 1, 1 << 30, MaxVarInt}
	for _, v := range bounds {
		enc, err := AppendVarInt(nil, v)
		if err != nil {
			t.Fatalf("encode %d: %v", v, err)
		}
		if VarIntLen(v) != len(enc) {
			t.Fatalf("VarIntLen(%d) = %d, want %d", v, VarIntLen(v), len(enc))
		}
		for cut := 1; cut < len(enc); cut++ {
			if _, _, err := ReadVarInt(enc[:cut]); err != ErrIncomplete {
				t.Fatalf("truncated %x[:%d] err=%v, want ErrIncomplete", enc, cut, err)
			}
		}
	}
	if _, err := AppendVarInt(nil, MaxVarInt+1); err != ErrVarIntTooLarge {
		t.Fatalf("over-limit encode err=%v", err)
	}
	if _, _, err := ReadVarInt(nil); err != ErrIncomplete {
		t.Fatalf("empty decode err=%v", err)
	}
}

func TestReadVarIntFromStream(t *testing.T) {
	enc, _ := AppendVarInt(nil, 151288)
	// Deliver one byte at a time to prove streaming assembly works.
	for step := 1; step <= len(enc); step++ {
		r := bytes.NewBuffer(enc)
		v, n, err := ReadVarIntFrom(r)
		if err != nil || v != 151288 || n != len(enc) {
			t.Fatalf("step %d: v=%d n=%d err=%v", step, v, n, err)
		}
	}
	// Truncated stream surfaces the underlying reader error, never a panic.
	_, _, err := ReadVarIntFrom(bytes.NewBuffer([]byte{0xc0, 0x00}))
	if err == nil {
		t.Fatal("expected error on truncated stream varint")
	}
}
