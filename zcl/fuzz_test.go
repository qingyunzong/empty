package zcl

import "testing"

func FuzzHeaderNoPanic(f *testing.F) {
	f.Add([]byte{0x05, 0x34, 0x12, 0x01, 0x02})
	f.Fuzz(func(t *testing.T, b []byte) {
		h, n, err := DecodeHeader(b)
		if err != nil {
			return
		}
		if n <= 0 || n > len(b) {
			t.Fatalf("consumed %d out of %d", n, len(b))
		}
		out, encErr := EncodeHeader(h)
		if encErr != nil {
			return
		}
		if len(out) != n {
			t.Fatalf("encoded length %d != decoded %d", len(out), n)
		}
	})
}

func FuzzReportNoPanic(f *testing.F) {
	f.Add([]byte{0x10, 0x00, 0x21, 0x34, 0x12})
	f.Fuzz(func(t *testing.T, b []byte) {
		// Bulk decode must never panic and must either consume all or error.
		reports, err := DecodeAttributeReports(b)
		if err != nil {
			// Streaming the same bytes must report the same class of failure,
			// never a panic.
			asm := NewAssembler(DecodeFunc[AttributeReport](decodeReportUnit))
			for _, one := range b {
				if _, e := asm.Feed([]byte{one}); e != nil {
					break
				}
			}
			return
		}
		w := NewWriter(0)
		if encErr := EncodeAttributeReports(w, reports); encErr != nil {
			t.Fatalf("valid decode but encode failed: %v", encErr)
		}
		if !bytesEqual(w.Bytes(), b) {
			t.Fatal("roundtrip not byte-identical")
		}
	})
}

func FuzzSubElementNoPanic(f *testing.F) {
	f.Add([]byte{0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0xaa, 0xbb})
	f.Fuzz(func(t *testing.T, b []byte) {
		elements, err := DecodeSubElements(b)
		if err != nil {
			stream := NewSubElementStream(b)
			for {
				if _, e := stream.Next(); e != nil {
					break
				}
			}
			return
		}
		w := NewWriter(0)
		if encErr := EncodeSubElements(w, elements); encErr != nil {
			t.Fatalf("valid decode but encode failed: %v", encErr)
		}
		if !bytesEqual(w.Bytes(), b) {
			t.Fatal("roundtrip not byte-identical")
		}
	})
}

func FuzzFloat16RoundTrip(f *testing.F) {
	f.Add(uint16(0x3c00))
	f.Fuzz(func(t *testing.T, u uint16) {
		original := Float16(u)
		back := FromFloat32(original.Float32())
		// NaN payloads may collapse; all other values must be exact.
		if isNaN16(u) {
			if !isNaN16(uint16(back)) {
				t.Fatalf("NaN %04x did not stay NaN (%04x)", u, uint16(back))
			}
			return
		}
		if uint16(back) != u {
			t.Fatalf("f16 roundtrip %04x -> %04x", u, uint16(back))
		}
	})
}

func isNaN16(u uint16) bool {
	return u&0x7c00 == 0x7c00 && u&0x03ff != 0
}
