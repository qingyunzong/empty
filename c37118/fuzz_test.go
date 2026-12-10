package c37118_test

import (
	"reflect"
	"testing"
)

// FuzzDecoder feeds arbitrary bytes to the decoder and asserts (a) no panic
// and (b) whole-input and 7-byte-chunk decoding produce identical frame and
// rejection sequences.
func FuzzDecoder(f *testing.F) {
	cfg := mustMarshal(f, testConfig())
	data := mustMarshal(f, testDataFrame())
	cmd := mustMarshal(f, testExtCommandFrame())
	stream := append(append(append([]byte{}, cfg...), data...), cmd...)
	f.Add(stream)
	f.Add([]byte{0xAA, 0x02, 0x00, 0x08, 0x99, 0xAA})
	f.Add([]byte{0x00, 0x11, 0x22, 0xAA, 0xAA, 0xAA})
	f.Add([]byte{0xAA, 0x32, 0xFF, 0xFF})
	inflated := append([]byte(nil), cfg...)
	inflated[34] = 0xFF
	inflated[35] = 0xFF
	f.Add(fixCRC(inflated))

	f.Fuzz(func(t *testing.T, input []byte) {
		if len(input) > 1<<20 {
			t.Skip("input beyond single-write limit")
		}
		ref, err := decodeChunks([][]byte{input})
		if err != nil {
			t.Fatalf("whole-input decode: %v", err)
		}
		got, err := decodeChunks(chunkEvery(input, 7))
		if err != nil {
			t.Fatalf("chunked decode: %v", err)
		}
		if !reflect.DeepEqual(ref, got) {
			t.Fatalf("chunked decode diverges from whole-input decode")
		}
	})
}
