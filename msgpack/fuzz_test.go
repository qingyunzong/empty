package msgpack

import "testing"

func FuzzRoundTrip(f *testing.F) {
	for _, v := range sampleValues() {
		raw, err := Marshal(v)
		if err != nil {
			f.Fatal(err)
		}
		f.Add(raw)
	}
	f.Fuzz(func(t *testing.T, wire []byte) {
		v, n, err := Decode(wire)
		if err != nil {
			return // 任意拒绝都是安全结果，关键是不能 panic
		}
		if n <= 0 || n > len(wire) {
			t.Fatalf("illegal consumed length %d for %d bytes", n, len(wire))
		}
		re, err := Marshal(v)
		if err != nil {
			t.Fatalf("re-marshal: %v", err)
		}
		v2, n2, err := Decode(re)
		if err != nil {
			t.Fatalf("re-decode: %v", err)
		}
		if n2 != len(re) || !v2.Equal(v) {
			t.Fatalf("fuzz roundtrip not stable")
		}
	})
}

func FuzzStreamConsistency(f *testing.F) {
	var wire []byte
	for _, v := range sampleValues() {
		raw, err := Marshal(v)
		if err != nil {
			f.Fatal(err)
		}
		wire = append(wire, raw...)
	}
	f.Add(1, 3)
	f.Fuzz(func(t *testing.T, chunkMin, chunkMax int) {
		if chunkMin < 1 {
			chunkMin = 1
		}
		if chunkMax < chunkMin {
			chunkMax = chunkMin
		}
		if chunkMax > 64 {
			chunkMax = 64
		}

		whole := NewStreamDecoder()
		if err := whole.Feed(wire); err != nil {
			t.Fatal(err)
		}
		gotWhole, errW := drain(whole)
		if errW != ErrIncomplete {
			t.Fatalf("whole feed ended with %v", errW)
		}

		chunked := NewStreamDecoder()
		var gotChunked []Value
		for pos := 0; pos < len(wire); {
			k := chunkMin + int(fastPos(uint64(pos), uint64(chunkMax-chunkMin+1)))
			if pos+k > len(wire) {
				k = len(wire) - pos
			}
			if err := chunked.Feed(wire[pos : pos+k]); err != nil {
				t.Fatal(err)
			}
			pos += k
			for {
				v, err := chunked.Next()
				if err == ErrIncomplete {
					break
				}
				if err != nil {
					t.Fatal(err)
				}
				gotChunked = append(gotChunked, v)
			}
		}
		if len(gotChunked) != len(gotWhole) {
			t.Fatalf("event count %d vs %d", len(gotChunked), len(gotWhole))
		}
		for i := range gotWhole {
			if !gotWhole[i].Equal(gotChunked[i]) {
				t.Fatalf("event %d diverges across feeding strategies", i)
			}
		}
	})
}

// fastPos 用确定性算术替代随机源，保证 fuzz 可复现。
func fastPos(seed, mod uint64) uint64 {
	if mod == 0 {
		return 0
	}
	x := seed*6364136223846793005 + 1442695040888963407
	return x % mod
}

func drain(sd *StreamDecoder) ([]Value, error) {
	var out []Value
	for {
		v, err := sd.Next()
		if err != nil {
			return out, err
		}
		out = append(out, v)
	}
}
