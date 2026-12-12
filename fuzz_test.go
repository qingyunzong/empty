package tracebatch

import (
	"bytes"
	"testing"
)

func FuzzDecodeStreaming(f *testing.F) {
	seedBatch := richBatch()
	seed, err := Encode(seedBatch)
	if err != nil {
		f.Fatal(err)
	}
	f.Add([]byte(nil))
	f.Add([]byte{0, 1, 2, 3})
	f.Add(seed)
	f.Add(seed[:len(seed)-1])

	f.Fuzz(func(t *testing.T, data []byte) {
		batch, err := Decode(data)
		if err == nil && batch == nil {
			t.Fatal("Decode returned nil batch without error")
		}

		reader := bytes.NewReader(data)
		_, _ = DecodeBatch(reader)

		_, _ = StreamSpans(bytes.NewReader(data), func(Span) error {
			return nil
		})

		if err == nil && batch != nil {
			reencoded, encodeErr := Encode(batch)
			if encodeErr != nil {
				t.Fatalf("Encode decoded batch failed: %v", encodeErr)
			}
			if _, decodeErr := Decode(reencoded); decodeErr != nil {
				t.Fatalf("re-encoded fuzz batch cannot decode: %v", decodeErr)
			}
		}
	})
}
