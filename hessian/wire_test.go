package hessian

import (
	"testing"
	"time"
)

// TestSpecVectors pins the encoder to canonical Caucho Hessian 2.0 wire
// bytes, guarding interoperation with Java/Ruby/JS implementations.
func TestSpecVectors(t *testing.T) {
	cases := []struct {
		name string
		v    any
		want []byte
	}{
		{"null", nil, []byte{tagNull}},
		{"true", true, []byte{tagTrue}},
		{"false", false, []byte{tagFalse}},
		{"int zero", int32(0), []byte{0x90}},
		{"int one", int32(1), []byte{0x91}},
		{"int minus one", int32(-1), []byte{0x8f}},
		{"int 47", int32(47), []byte{0xbf}},
		{"int 48", int32(48), []byte{0xc8, 0x30}},
		{"int min32", int32(-2147483648), []byte{tagInt, 0x80, 0x00, 0x00, 0x00}},
		{"long zero", int64(0), []byte{0xe0}},
		{"long 15", int64(15), []byte{0xef}},
		{"double zero", float64(0), []byte{0x5b}},
		{"double one", float64(1), []byte{0x5c}},
		{"double 127", float64(127), []byte{tagDoubleByte, 0x7f}},
		{"empty string", "", []byte{0x00}},
		{"string ok", "ok", []byte{0x02, 'o', 'k'}},
		{"empty binary", []byte{}, []byte{0x20}},
		{"binary 3", []byte{1, 2, 3}, []byte{0x23, 1, 2, 3}},
		{"empty list", []any{}, []byte{listFixDirect}},
		{"empty map", map[string]any{}, append([]byte{tagMapUntyped}, tagEnd)},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			got, err := Marshal(c.v)
			if err != nil {
				t.Fatal(err)
			}
			if !bytesEqual(got, c.want) {
				t.Fatalf("wire mismatch\n got: % x\nwant: % x", got, c.want)
			}
			dec := NewDecoder(c.want)
			out, err := dec.Decode()
			if err != nil {
				t.Fatalf("decode vector: %v", err)
			}
			if c.v == nil && out != nil {
				t.Fatalf("nil vector: %v", out)
			}
		})
	}
}

func TestDateVectors(t *testing.T) {
	// x4b followed by 32-bit minutes since epoch.
	epoch := []byte{tagDateMinutes, 0x00, 0x00, 0x00, 0x00}
	out, err := Unmarshal(epoch)
	if err != nil {
		t.Fatal(err)
	}
	if !out.(time.Time).Equal(time.Unix(0, 0).UTC()) {
		t.Fatalf("epoch: %v", out)
	}

	millis := []byte{tagDateMillis, 0, 0, 0, 0, 0, 0, 0x01, 0x00}
	out2, err := Unmarshal(millis)
	if err != nil {
		t.Fatal(err)
	}
	if out2.(time.Time).UnixMilli() != 256 {
		t.Fatalf("millis: %v", out2)
	}
}

func TestChunkedStringReassembly(t *testing.T) {
	// Two non-final 5-rune chunks then a final 2-rune chunk, all ASCII.
	payload := []byte{
		tagStringChunk, 0x00, 0x05, 'h', 'e', 'l', 'l', 'o',
		tagStringChunk, 0x00, 0x05, 'w', 'o', 'r', 'l', 'd',
		tagStringFinal, 0x00, 0x02, '!', '!',
	}
	out, err := Unmarshal(payload)
	if err != nil {
		t.Fatal(err)
	}
	if out != "helloworld!!" {
		t.Fatalf("reassembly: %q", out)
	}

	// Chunk header claims more runes than remain.
	bad := []byte{tagStringChunk, 0x00, 0x05, 'a', 'b'}
	if _, err := Unmarshal(bad); err == nil {
		t.Fatal("expected truncated chunk error")
	}
}

func TestChunkedBinaryReassembly(t *testing.T) {
	payload := []byte{
		tagBinaryChunk, 0x00, 0x03, 1, 2, 3,
		tagBinaryFinal, 0x00, 0x02, 4, 5,
	}
	out, err := Unmarshal(payload)
	if err != nil {
		t.Fatal(err)
	}
	if !bytesEqual(out.([]byte), []byte{1, 2, 3, 4, 5}) {
		t.Fatalf("binary reassembly: %v", out)
	}
}

func TestDecodeCyclePolicy(t *testing.T) {
	// Hand-built self-referential fixed list: slot 0 list whose element is
	// ref 0.
	selfish := []byte{
		listFixDirect + 1, // fixed untyped list, length 1 -> allocates ref 0
		tagRef, 0x90,      // ref 0 -> the list itself
	}
	if _, err := Unmarshal(selfish); err != ErrCircularGraph {
		t.Fatalf("cycle default: %v", err)
	}
	cfg := Config{AllowCycles: true}
	out, err := NewDecoderWithConfig(selfish, cfg).Decode()
	if err != nil {
		t.Fatalf("allow cycle: %v", err)
	}
	sl := out.([]any)
	if len(sl) != 1 {
		t.Fatalf("cycle list len: %d", len(sl))
	}
	if !samePointer(sl[0], sl) {
		t.Fatal("self reference identity not preserved")
	}

	// Forward reference (ref 5 with no slots) is always rejected.
	fwd := []byte{tagRef, tagInt, 0, 0, 0, 5}
	if _, err := Unmarshal(fwd); err != ErrRefOutOfRange {
		t.Fatalf("forward ref: %v", err)
	}
}

func TestClassDefIndexGuards(t *testing.T) {
	// Direct object tag with no class definition seen.
	if _, err := Unmarshal([]byte{objectDirectBase + 3}); err != ErrClassOutOfRange {
		t.Fatalf("direct class oob: %v", err)
	}
	// 'O' with 32-bit class id beyond defs.
	if _, err := Unmarshal([]byte{tagObject, tagInt, 0, 0, 0, 9}); err != ErrClassOutOfRange {
		t.Fatalf("O class oob: %v", err)
	}
}
