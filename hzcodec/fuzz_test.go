package hzcodec

import (
	"errors"
	"testing"
)

// FuzzDecoder throws arbitrary bytes at the decoder. It must never panic and
// either produce messages that re-encode identically or return a typed error.
func FuzzDecoder(f *testing.F) {
	seeds := [][]byte{
		{},
		{0, 0, 0, 6, 0, 0},
		rawFrame(FlagUnfragmented|FlagFinal, []byte("seed")),
		rawFrameBytes(HeaderLen, FlagBegin, nil),
		rawFrameBytes(2, 0xffff, []byte("z")),
	}
	for _, s := range seeds {
		f.Add(s)
	}

	f.Fuzz(func(t *testing.T, data []byte) {
		defer func() {
			if r := recover(); r != nil {
				t.Fatalf("panic: %v", r)
			}
		}()

		d, err := NewDecoder(WithMaxMessageSize(1024), WithMaxDepth(8))
		if err != nil {
			t.Fatal(err)
		}
		msgs, _, werr := d.Write(data)
		cerr := d.Close()

		if werr == nil {
			for _, m := range msgs {
				wire, err := EncodeMessage(m, WithMaxMessageSize(1024), WithMaxDepth(8))
				if err != nil {
					t.Fatalf("decoded message rejected by encoder: %v", err)
				}
				d2, _ := NewDecoder(WithMaxMessageSize(1024), WithMaxDepth(8))
				back, _, err := d2.Write(wire)
				if err != nil || len(back) != 1 {
					t.Fatalf("round trip failed: %v", err)
				}
				assertMessageEqual(t, back[0], m)
			}
			if cerr != nil && !errors.Is(cerr, ErrTruncated) {
				t.Fatalf("unexpected close error: %v", cerr)
			}
		}
	})
}
