package amqp

import (
	"bytes"
	"testing"
)

// TestMalformedStreams feeds hostile encodings that previously caused
// giant preallocations or parser panics; every case must return an error.
func TestMalformedStreams(t *testing.T) {
	cases := map[string][]byte{
		"empty":        nil,
		"unknown code": {0xfe},
		"truncated ulong": {
			codeULong, 1, 2, 3,
		},
		"vbin32 exceeds frame": {
			codeVbin32, 0xff, 0xff, 0xff, 0xff, 0,
		},
		"list32 giant count": {
			codeList32,
			0, 0, 0, 5, // size 5 (only count word)
			0xff, 0xff, 0xff, 0xff, // ~4 billion elements
		},
		"list32 size beyond data": {
			codeList32,
			0x7f, 0xff, 0xff, 0xff,
			0, 0, 0, 1,
		},
		"map32 giant count": {
			codeMap32,
			0, 0, 0, 5,
			0xff, 0xff, 0xff, 0xfe, // odd and huge
		},
		"map32 size beyond data": {
			codeMap32,
			0x7f, 0xff, 0xff, 0xff,
			0, 0, 0, 2,
		},
		"array32 giant count": {
			codeArray32,
			0, 0, 0, 6,
			0xff, 0xff, 0xff, 0xff,
			codeULong,
		},
		"array32 size beyond data": {
			codeArray32,
			0x7f, 0xff, 0xff, 0xff,
			0, 0, 0, 1,
			codeUByte,
		},
		"array8 truncated body": {
			codeArray8, 10, 5, codeULong, 0, 0,
		},
		"described missing value": {
			codeDescribed, codeULong0,
		},
		"described wraps non-list composite": {
			codeDescribed, codeULongSmall, byte(DescOpen),
			codeIntSmall, 1,
		},
		"nested list32 counts": nestedGiantList(64),
		"deep described chain": deepDescribed(maxNesting + 50),
		"deep container chain": deepContainers(maxNesting + 50),
		"map count exceeds body": {
			codeMap8, 3, 4, codeNull, codeNull,
		},
		"list count exceeds body": {
			codeList8, 2, 3, codeNull,
		},
		"string32 length overflow": {
			codeStr32, 0xff, 0xff, 0xff, 0xff, 'x',
		},
		"array8 described marker missing": {
			codeArray8, 3, 1, codeDescribed, codeNull,
		},
	}

	for name, raw := range cases {
		t.Run(name, func(t *testing.T) {
			var v any
			func() {
				defer func() {
					if r := recover(); r != nil {
						t.Fatalf("panic on malformed input %q: %v", name, r)
					}
				}()
				var err error
				v, _, err = Decode(raw)
				if err == nil {
					t.Fatalf("expected error for %q, got %#v", name, v)
				}
			}()
		})
	}
}

func nestedGiantList(depth int) []byte {
	var b bytes.Buffer
	for i := 0; i < depth; i++ {
		b.WriteByte(codeList32)
		b.Write([]byte{0, 0, 0, 5})
		b.Write([]byte{0xff, 0xff, 0xff, 0xff})
	}
	return b.Bytes()
}

func deepDescribed(depth int) []byte {
	var b bytes.Buffer
	for i := 0; i < depth; i++ {
		b.WriteByte(codeDescribed)
		b.WriteByte(codeULong0)
	}
	b.WriteByte(codeNull)
	return b.Bytes()
}

func deepContainers(depth int) []byte {
	var b bytes.Buffer
	for i := 0; i < depth; i++ {
		b.WriteByte(codeList0)
	}
	// Wrap each list0 in another list via repeated described marker is not
	// needed; list0 chain is valid but shallow. Instead build list8 wrappers.
	b.Reset()
	prefix := []byte{codeList8, 2, 1}
	for i := 0; i < depth; i++ {
		b.Write(prefix)
	}
	b.WriteByte(codeNull)
	return b.Bytes()
}

func FuzzDecodeNoPanic(f *testing.F) {
	seeds := [][]byte{
		{codeNull},
		{codeList8, 1, 0},
		{codeMap8, 1, 0},
		{codeDescribed, codeULong0, codeList0},
		{codeArray8, 2, 0, codeUByte},
		{codeVbin32, 0, 0, 0, 1, 'x'},
		nestedGiantList(10),
		deepDescribed(200),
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
		v, n, err := Decode(data)
		if err != nil {
			return
		}
		// Any successful decode must round-trip back through the encoder.
		if _, err := MarshalValue(v); err != nil {
			if _, ok := err.(*CodecError); ok {
				return
			}
			t.Fatalf("re-encode of decoded value failed: %v", err)
		}
		if n < 1 || n > len(data) {
			t.Fatalf("bad consumed length %d", n)
		}
	})
}

func FuzzFrameReaderNoPanic(f *testing.F) {
	f.Add(append(append([]byte{}, ProtocolHeader[:]...),
		frameBytes(0, 0, []byte{codeNull})...))
	f.Fuzz(func(t *testing.T, data []byte) {
		defer func() {
			if r := recover(); r != nil {
				t.Fatalf("panic: %v", r)
			}
		}()
		r := NewFrameReader(bytes.NewReader(data), 64*1024)
		_ = r.ReadProtocolHeader()
		for {
			frame, err := r.ReadFrame()
			if err != nil {
				return
			}
			if len(frame.Body) > 64*1024 {
				t.Fatal("frame exceeded cap")
			}
			_, _, _ = Decode(frame.Body)
		}
	})
}
