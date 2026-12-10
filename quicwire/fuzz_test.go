package quicwire

import (
	"bytes"
	"testing"
)

// FuzzParseFrame throws arbitrary bytes at the packet parser and the
// streaming parser; both must return errors instead of panicking. Any input
// that parses must re-marshal to the identical wire bytes.
func FuzzParseFrame(f *testing.F) {
	seeds := [][]byte{
		{0x00},
		{0x01},
		{0x1f},
		{TypeCrypto, 0x00, 0x00},
		{TypeAck, 0x40, 0x0a, 0x00},
		{TypeStream | StreamLen, 0x00, 0x02, 'h', 'i'},
		{TypeHandshakeDone},
	}
	for _, s := range seeds {
		f.Add(s)
	}
	f.Fuzz(func(t *testing.T, b []byte) {
		rest := b
		for len(rest) > 0 {
			frame, n, err := ParseFrame(rest)
			if err != nil {
				if n != 0 {
					t.Fatalf("error with non-zero consume %d", n)
				}
				return
			}
			if n <= 0 || n > len(rest) {
				t.Fatalf("consumed %d of %d", n, len(rest))
			}
			reencoded, err := MarshalFrame(frame)
			if err != nil {
				t.Fatalf("re-marshal: %v", err)
			}
			if !bytes.Equal(reencoded, rest[:n]) {
				t.Fatalf("wire mismatch:\n got %x\nwant %x", reencoded, rest[:n])
			}
			rest = rest[n:]
		}

		// Streaming parser on the same bytes.
		r := NewStreamReader(bytes.NewReader(append([]byte(nil), b...)))
		for {
			_, _, err := r.ReadFrame()
			if err != nil {
				return
			}
		}
	})
}

// FuzzVarInt round-trips random varint buffers.
func FuzzVarInt(f *testing.F) {
	f.Add(uint64(0))
	f.Add(uint64(MaxVarInt))
	f.Add(uint64(1 << 30))
	f.Fuzz(func(t *testing.T, v uint64) {
		enc, err := AppendVarInt(nil, v)
		if v > MaxVarInt {
			if err != ErrVarIntTooLarge {
				t.Fatalf("over-limit err=%v", err)
			}
			return
		}
		if err != nil {
			t.Fatal(err)
		}
		dec, n, err := ReadVarInt(enc)
		if err != nil || dec != v || n != len(enc) {
			t.Fatalf("roundtrip v=%d dec=%d n=%d err=%v", v, dec, n, err)
		}
	})
}
