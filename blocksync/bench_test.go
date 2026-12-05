package blocksync

import (
	"bytes"
	"math/rand"
	"testing"
)

func BenchmarkSignatureDeltaPatch(b *testing.B) {
	const size = 4 << 20 // 4 MiB baseline
	base := make([]byte, size)
	rng := rand.New(rand.NewSource(2026))
	rng.Read(base)

	// Scattered single-byte edits plus a head insertion, like the field
	// scenario the protocol is designed for.
	target := make([]byte, 0, size+1)
	target = append(target, 0x01)
	target = append(target, base...)
	for _, off := range []int{100, 4096, 1 << 20, size - 3} {
		target[off] ^= 0x5A
	}

	b.SetBytes(size)
	b.ResetTimer()
	for n := 0; n < b.N; n++ {
		sig, err := BuildSignature(bytes.NewReader(base), int64(len(base)), Options{BlockSize: 4096})
		if err != nil {
			b.Fatal(err)
		}
		var delta bytes.Buffer
		if _, err := GenerateDelta(bytes.NewReader(target), sig, &delta); err != nil {
			b.Fatal(err)
		}
		var out bytes.Buffer
		if err := Patch(bytes.NewReader(delta.Bytes()), bytes.NewReader(base), int64(len(base)), &out); err != nil {
			b.Fatal(err)
		}
		if !bytes.Equal(out.Bytes(), target) {
			b.Fatal("benchmark round-trip mismatch")
		}
		b.ReportMetric(float64(delta.Len())/float64(size), "delta-ratio")
	}
}
