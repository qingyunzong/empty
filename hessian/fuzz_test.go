package hessian

import (
	"math/rand"
	"testing"
	"unicode/utf8"
)

// FuzzDecode feeds arbitrary bytes to the decoder. It must never panic and
// must only return documented error classes or a valid value.
func FuzzDecode(f *testing.F) {
	seeds := [][]byte{
		{}, {tagNull}, {tagTrue}, {0x90}, {tagInt, 1, 2, 3, 4},
		{tagListFix, 0x92, 0x90, 0x91},
		{tagMapUntyped, 0x00, tagNull, tagEnd},
		{tagRef, 0x90}, {0x40}, {0x45}, {0x50},
		{tagStringChunk, 0, 5, 'a'},
		{objectDirectBase},
		{tagClassDef, 0x00, 0x91, 0x00, objectDirectBase},
	}
	for _, s := range seeds {
		f.Add(s)
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("decoder panic on % x: %v", data, r)
				}
			}()
			dec := NewDecoder(data)
			v, err := dec.Decode()
			if err != nil {
				return
			}
			// Any successfully decoded value must re-encode without panic.
			// NaN/Inf have no Hessian representation and are correctly rejected.
			if !containsNonFinite(v) {
				if _, err := Marshal(v); err != nil {
					t.Fatalf("re-encode of decoded value failed: %v", err)
				}
			}
		}()
	})
}

// FuzzRoundTrip generates structured Go values, encodes them, decodes them,
// and re-encodes to assert deterministic, panic-free round trips.
func FuzzRoundTrip(f *testing.F) {
	f.Add(int64(1), "x", 3.5, true)
	f.Fuzz(func(t *testing.T, a int64, b string, c float64, d bool) {
		if !utf8.ValidString(b) {
			t.Skip()
		}
		v := []any{a, b, c, d, []byte(b), map[string]int64{b: a}}
		data, err := Marshal(v)
		if err != nil {
			t.Skip()
		}
		out, err := Unmarshal(data)
		if err != nil {
			t.Fatalf("decode: %v", err)
		}
		data2, err := Marshal(out)
		if err != nil {
			t.Fatalf("re-encode: %v", err)
		}
		if string(data) != string(data2) {
			t.Fatalf("non-deterministic round trip\n % x\n % x", data, data2)
		}
	})
}

func TestFuzzShortCorpus(t *testing.T) {
	if testing.Short() {
		t.Skip()
	}
	rng := rand.New(rand.NewSource(1))
	buf := make([]byte, 64)
	for i := 0; i < 20000; i++ {
		n := rng.Intn(len(buf))
		for j := 0; j < n; j++ {
			buf[j] = byte(rng.Intn(256))
		}
		dec := NewDecoder(buf[:n])
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("panic at %d (% x): %v", i, buf[:n], r)
				}
			}()
			_, _ = dec.Decode()
		}()
	}
}

func containsNonFinite(v any) bool {
	switch x := v.(type) {
	case float64:
		return mathIsBad(x)
	case float32:
		return mathIsBad(float64(x))
	case []any:
		for _, e := range x {
			if containsNonFinite(e) {
				return true
			}
		}
	case map[any]any:
		for _, e := range x {
			if containsNonFinite(e) {
				return true
			}
		}
	}
	return false
}

func mathIsBad(f float64) bool {
	return f != f || f > 1.7976931348623157e308 || f < -1.7976931348623157e308
}
